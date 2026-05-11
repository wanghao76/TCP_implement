#include "tcp_sponge_socket.hh"

#include "parser.hh"
#include "tun.hh"
#include "util.hh"

#include <cstddef>
#include <exception>
#include <iostream>
#include <stdexcept>
#include <string>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <unistd.h>
#include <utility>

using namespace std;

// TCP 定时器精度：每 10ms 触发一次 tick，推进重传超时计数
static constexpr size_t TCP_TICK_MS = 10;

// ============================================================================
// _tcp_loop —— 事件循环主体，整个协议栈的"心跳"
//
// 【调用时机】
//   - connect()           : 握手期间在应用线程跑，阻塞到离开 SYN_SENT
//   - listen_and_accept() : 握手期间在应用线程跑，阻塞到进入 ESTABLISHED
//   - _tcp_main()         : 连接建立后在后台线程跑，condition 始终 true，
//                           直到连接关闭或 _abort 被置位
//
// 【每次迭代做三件事】
//   1. wait_next_event(10ms)：poll(2) 等待任意 fd 就绪，最多等 10ms
//      - 有 fd 就绪  → 触发对应 Rule 的 callback（收包/发包/读写管道）
//      - 超时        → 正常，继续执行下面的 tick
//      - Exit        → 所有 Rule 已取消（连接彻底关闭），退出循环
//   2. tick(elapsed_ms)：把经过的真实时间告诉 TCPConnection，
//      TCPConnection 用它推进重传超时计时器（RTO）
//   3. condition()：由调用方控制是否继续（握手完成后停止）
// ============================================================================
template <typename AdaptT>
void TCPSpongeSocket<AdaptT>::_tcp_loop(const function<bool()> &condition) {
    auto base_time = timestamp_ms();
    while (condition()) {
        auto ret = _eventloop.wait_next_event(TCP_TICK_MS);
        if (ret == EventLoop::Result::Exit or _abort) {
            break;  // 连接关闭 或 外部强制终止
        }

        if (_tcp.value().active()) {
            const auto next_time = timestamp_ms();
            _tcp.value().tick(next_time - base_time);       // 推进 TCP 定时器（重传超时等）
            _datagram_adapter.tick(next_time - base_time);  // 适配器定时（目前是空操作）
            base_time = next_time;
        }
    }
}

// ============================================================================
// 私有构造函数（委托目标）—— 接管 socketpair 和底层适配器完成初始化
//
// socketpair() 返回两个互联的 Unix 域套接字 [fd0, fd1]：
//   - fd0 → 父类 LocalStreamSocket：暴露给应用层（用户 read/write 的端）
//   - fd1 → _thread_data：TCP 后台线程持有，读写数据与应用层交换
//   两个 fd 像双向管道：写 fd0 的数据可从 fd1 读出，反之亦然。
//
// _thread_data 设为非阻塞（set_blocking(false)）：
//   后台线程由 poll 驱动，永远不应阻塞在 read/write 系统调用上。
//   非阻塞模式确保即使 EventLoop 的 interest() 误判也不会死锁。
// ============================================================================
template <typename AdaptT>
TCPSpongeSocket<AdaptT>::TCPSpongeSocket(pair<FileDescriptor, FileDescriptor> data_socket_pair,
                                         AdaptT &&datagram_interface)
    : LocalStreamSocket(move(data_socket_pair.first))   // fd0 给应用层
    , _thread_data(move(data_socket_pair.second))        // fd1 给 TCP 线程
    , _datagram_adapter(move(datagram_interface)) {      // 底层传输适配器
    _thread_data.set_blocking(false);  // TCP 线程侧必须非阻塞
}

// ============================================================================
// _initialize_TCP —— 构造 TCPConnection 并接好所有 I/O 管线
//
// 调用时机：connect() 或 listen_and_accept() 开头各调用一次。
// 本函数做两件事：① 构造 TCPConnection  ② 注册四条 EventLoop Rule
// ============================================================================
template <typename AdaptT>
void TCPSpongeSocket<AdaptT>::_initialize_TCP(const TCPConfig &config) {
    _tcp.emplace(config);  // 构造 TCPConnection（含 TCPSender + TCPReceiver）

    // ------------------------------------------------------------------
    // Rule 1：网络 → TCPConnection（收包方向）
    //
    // 监控：_datagram_adapter 可读（有新包从网络到来）
    // 触发条件：连接仍活跃（_tcp->active()）
    // 动作：
    //   adapter.read()：从 UDP/TUN 读字节流并解析为 TCPSegment
    //                   （不属于本连接的包自动过滤，返回空）
    //   _tcp->segment_received()：交给 TCPConnection 处理
    //     → TCPReceiver：更新窗口，数据交给 StreamReassembler 重组
    //     → TCPSender：处理 ACK，滑动发送窗口
    //     → 若需要回复 ACK/RST，放入 segments_out（Rule4 负责发出）
    // ------------------------------------------------------------------
    _eventloop.add_rule(_datagram_adapter,
                        Direction::In,
                        [&] {
                            auto seg = _datagram_adapter.read();
                            if (seg) {
                                _tcp->segment_received(move(seg.value()));
                            }

                            // 调试：发出的字节全部被 ACK 后打印一次
                            if (_thread_data.eof() and _tcp.value().bytes_in_flight() == 0 and not _fully_acked) {
                                cerr << "DEBUG: Outbound stream to "
                                     << _datagram_adapter.config().destination.to_string()
                                     << " has been fully acknowledged.\n";
                                _fully_acked = true;
                            }
                        },
                        [&] { return _tcp->active(); });

    // ------------------------------------------------------------------
    // Rule 2：应用层写入 → TCPConnection 发送缓冲区（发送方向 上半段）
    //
    // 监控：_thread_data 可读（应用通过 fd0 写了数据，fd1 这里能读到）
    // 触发条件：连接活跃 && 出方向未关闭 && TCPSender 仍有发送窗口
    // 动作：
    //   read(remaining_outbound_capacity())：只读"窗口允许的量"，防止超出 ByteStream 容量
    //   _tcp->write(data)：写入 TCPSender 的发送 ByteStream，fill_window 后续打包发出
    //   若管道 EOF（应用关闭写端）→ end_input_stream() → TCPSender 发出 FIN
    // 取消回调（interest 永久 false 时调用）：确保 FIN 一定被触发
    // ------------------------------------------------------------------
    _eventloop.add_rule(
        _thread_data,
        Direction::In,
        [&] {
            const auto data = _thread_data.read(_tcp->remaining_outbound_capacity());
            const auto len = data.size();
            const auto amount_written = _tcp->write(move(data));
            if (amount_written != len) {
                // TCPConnection::write 承诺接受 remaining_outbound_capacity() 以内的量
                throw runtime_error("TCPConnection::write() accepted less than advertised length");
            }

            if (_thread_data.eof()) {
                // 应用写端关闭 → 触发 FIN（四次挥手的第一步）
                _tcp->end_input_stream();
                _outbound_shutdown = true;

                // debugging output:
                cerr << "DEBUG: Outbound stream to " << _datagram_adapter.config().destination.to_string()
                     << " finished (" << _tcp.value().bytes_in_flight() << " byte"
                     << (_tcp.value().bytes_in_flight() == 1 ? "" : "s") << " still in flight).\n";
            }
        },
        // interest：三个条件同时满足才 poll 此 fd
        [&] { return (_tcp->active()) and (not _outbound_shutdown) and (_tcp->remaining_outbound_capacity() > 0); },
        // cancel（fd 挂起时）：保证 FIN 一定被触发
        [&] {
            _tcp->end_input_stream();
            _outbound_shutdown = true;
        });

    // ------------------------------------------------------------------
    // Rule 3：TCPConnection 接收缓冲区 → 应用层读取（接收方向 下半段）
    //
    // 监控：_thread_data 可写（管道有空间，可以把已重组数据塞给应用）
    // 触发条件：inbound_stream 有数据，或流已结束/出错但尚未通知应用
    // 动作：
    //   peek_output() + write(false) + pop_output(bytes_written)
    //   这是"零拷贝部分写"的标准处理：先预览，写入管道，只弹出实际写出的字节
    //   若流结束/RST → shutdown(SHUT_WR)：关闭管道写端，应用 read() 返回 EOF
    // ------------------------------------------------------------------
    _eventloop.add_rule(
        _thread_data,
        Direction::Out,
        [&] {
            ByteStream &inbound = _tcp->inbound_stream();
            // peek_output + pop_output：只消费实际写出的字节（处理管道部分写）
            const size_t amount_to_write = min(size_t(65536), inbound.buffer_size());
            const std::string buffer = inbound.peek_output(amount_to_write);
            const auto bytes_written = _thread_data.write(move(buffer), false);
            inbound.pop_output(bytes_written);

            if (inbound.eof() or inbound.error()) {
                // 对端发了 FIN 或 RST → 告知应用层：入方向结束
                _thread_data.shutdown(SHUT_WR);
                _inbound_shutdown = true;

                // debugging output:
                cerr << "DEBUG: Inbound stream from " << _datagram_adapter.config().destination.to_string()
                     << " finished " << (inbound.error() ? "with an error/reset.\n" : "cleanly.\n");
                if (_tcp.value().state() == TCPState::State::TIME_WAIT) {
                    // TIME_WAIT：本端已收到对端 FIN，等待 2MSL 防止延迟包干扰下一连接
                    cerr << "DEBUG: Waiting for lingering segments (e.g. retransmissions of FIN) from peer...\n";
                }
            }
        },
        [&] {
            // 有数据可转发，或者流结束但 EOF 信号还没传给应用
            return (not _tcp->inbound_stream().buffer_empty()) or
                   ((_tcp->inbound_stream().eof() or _tcp->inbound_stream().error()) and not _inbound_shutdown);
        });

    // ------------------------------------------------------------------
    // Rule 4：TCPConnection 发送队列 → 网络（发送方向 下半段）
    //
    // 监控：_datagram_adapter 可写（底层 fd 有空间发送）
    // 触发条件：segments_out 队列非空
    // 动作：
    //   循环取出所有待发 TCPSegment，逐一交给适配器序列化并发出：
    //   UDP 路径：seg.serialize() → UDP payload → UDPSocket.sendto()
    //   TUN 路径：wrap_tcp_in_ip(seg) → IPv4Datagram.serialize() → TunFD.write()
    //
    // 【闭环】Rule1 收到包后 segment_received() 可能生成 ACK/RST 放入 segments_out，
    //         Rule4 在同一轮或下一轮 wait_next_event 中把它们发出去。
    // ------------------------------------------------------------------
    _eventloop.add_rule(_datagram_adapter,
                        Direction::Out,
                        [&] {
                            while (not _tcp->segments_out().empty()) {
                                _datagram_adapter.write(_tcp->segments_out().front());
                                _tcp->segments_out().pop();
                            }
                        },
                        [&] { return not _tcp->segments_out().empty(); });
}

// socketpair(AF_UNIX, SOCK_STREAM) 创建两个互联的 Unix 域套接字。
// SOCK_STREAM 保证有序字节流语义，与 TCP 匹配，便于应用层 read/write。
static inline pair<FileDescriptor, FileDescriptor> socket_pair_helper(const int type) {
    int fds[2];
    SystemCall("socketpair", ::socketpair(AF_UNIX, type, 0, static_cast<int *>(fds)));
    return {FileDescriptor(fds[0]), FileDescriptor(fds[1])};
}

// 公共构造函数：先用 socketpair 创建通信管道，再委托给私有构造函数完成初始化。
// "委托构造"模式：公共接口简洁，复杂初始化逻辑集中在私有版本。
template <typename AdaptT>
TCPSpongeSocket<AdaptT>::TCPSpongeSocket(AdaptT &&datagram_interface)
    : TCPSpongeSocket(socket_pair_helper(SOCK_STREAM), move(datagram_interface)) {}

// ============================================================================
// 析构函数 —— 对象销毁时若连接未关闭，强制终止（效果等同于对端感知到 RST）
//
// 正常流程应调用 wait_until_closed() 优雅关闭（四次挥手）。
// 若用户忘记调用而直接销毁对象：
//   1. 打印警告提示
//   2. _abort = true（atomic 写）→ 后台线程在下一次循环检测到后退出 _tcp_loop
//   3. join()：等待后台线程彻底退出
//      （std::thread 析构前必须 join 或 detach，否则调用 std::terminate）
// ============================================================================
template <typename AdaptT>
TCPSpongeSocket<AdaptT>::~TCPSpongeSocket() {
    try {
        if (_tcp_thread.joinable()) {
            cerr << "Warning: unclean shutdown of TCPSpongeSocket\n";
            _abort.store(true);  // 通知后台线程退出
            _tcp_thread.join();  // 等待线程结束，避免悬空线程
        }
    } catch (const exception &e) {
        cerr << "Exception destructing TCPSpongeSocket: " << e.what() << endl;
    }
}

// ============================================================================
// wait_until_closed —— 优雅关闭，等待四次挥手 + TIME_WAIT 完成后返回
//
// 【调用时机】应用主动结束通信后调用（见 tcp_echo_client.cc 结尾）
// 【流程】
//   1. shutdown(SHUT_RDWR)：关闭 socketpair 应用侧（fd0）的读写端
//      - SHUT_WR 效果：fd0 写端关闭 → fd1 读出 EOF → Rule2 cancel 回调
//        → end_input_stream() → TCPSender 发出 FIN（挥手第一步）
//      - SHUT_RD 效果：fd0 读端关闭，应用不再读数据
//   2. join()：阻塞等待后台线程结束
//      后台线程完成：收到对端 FIN+ACK → 回最终 ACK → TIME_WAIT → 2MSL 超时
//      → EventLoop 所有 Rule 取消 → Result::Exit → _tcp_loop 退出
//      → _tcp_main 返回 → 线程结束 → join 返回
// ============================================================================
template <typename AdaptT>
void TCPSpongeSocket<AdaptT>::wait_until_closed() {
    shutdown(SHUT_RDWR);  // 触发 FIN，通知对端本端不再发送数据
    if (_tcp_thread.joinable()) {
        cerr << "DEBUG: Waiting for clean shutdown... ";
        _tcp_thread.join();  // 阻塞直到四次挥手 + TIME_WAIT 全部完成
        cerr << "done.\n";
    }
}

// ============================================================================
// connect —— 主动发起 TCP 连接（三次握手），握手完成前阻塞在应用线程
//
// 【流程详解】
//   ① _initialize_TCP：构造 TCPConnection，注册四条 Rule
//   ② config_mut() = c_ad：配置目标 IP:Port
//   ③ _tcp->connect()：
//      TCPSender::fill_window() 生成 SYN 放入 segments_out，状态 CLOSED → SYN_SENT
//      （此时 Rule4 尚未运行，SYN 还没真正发出）
//   ④ _tcp_loop(state == SYN_SENT)：在应用线程跑事件循环
//      - 第一轮：_datagram_adapter 可写 → Rule4 → SYN 真正发出
//      - 等待对端 SYN+ACK：Rule1 → segment_received()
//        → TCPReceiver 处理 SYN+ACK → 状态 ESTABLISHED → Rule4 → ACK 发出
//      - condition() 返回 false（已离开 SYN_SENT）→ 循环退出
//   ⑤ 启动后台线程（_tcp_main），应用线程从此可自由 read/write
// ============================================================================
template <typename AdaptT>
void TCPSpongeSocket<AdaptT>::connect(const TCPConfig &c_tcp, const FdAdapterConfig &c_ad) {
    if (_tcp) {
        throw runtime_error("connect() with TCPConnection already initialized");
    }

    _initialize_TCP(c_tcp);               // ① 构造 TCPConnection，注册四条 Rule
    _datagram_adapter.config_mut() = c_ad;  // ② 配置目标地址

    cerr << "DEBUG: Connecting to " << c_ad.destination.to_string() << "... ";
    _tcp->connect();  // ③ 生成 SYN，状态 CLOSED → SYN_SENT

    // 验证后置条件
    const TCPState expected_state = TCPState::State::SYN_SENT;
    if (_tcp->state() != expected_state) {
        throw runtime_error("After TCPConnection::connect(), state was " + _tcp->state().name() + " but expected " +
                            expected_state.name());
    }

    // ④ 在应用线程阻塞，直到三次握手完成（离开 SYN_SENT）
    _tcp_loop([&] { return _tcp->state() == TCPState::State::SYN_SENT; });
    cerr << "done.\n";

    // ⑤ 握手完成，将后续 I/O 交给后台线程
    _tcp_thread = thread(&TCPSpongeSocket::_tcp_main, this);
}

// ============================================================================
// listen_and_accept —— 被动接受 TCP 连接（服务端视角），握手完成前阻塞
//
// 【流程详解】
//   ① _initialize_TCP + config_mut()：同 connect
//   ② set_listening(true)：适配器进入监听模式
//      read() 接受来自任意地址的第一个 SYN，并记录来源为 config().destination
//   ③ _tcp_loop(LISTEN || SYN_RCVD || SYN_SENT)：在应用线程阻塞
//      - 收到客户端 SYN → Rule1 → segment_received() → 状态 LISTEN → SYN_RCVD
//        → TCPSender 生成 SYN+ACK → Rule4 → SYN+ACK 发出
//      - 收到客户端 ACK → Rule1 → segment_received() → 状态 SYN_RCVD → ESTABLISHED
//        → condition() 返回 false → 循环退出
//   ④ 启动后台线程（同 connect）
//
// 【限制】只能接受一个连接（无 backlog 队列），适合教学场景。
// ============================================================================
template <typename AdaptT>
void TCPSpongeSocket<AdaptT>::listen_and_accept(const TCPConfig &c_tcp, const FdAdapterConfig &c_ad) {
    if (_tcp) {
        throw runtime_error("listen_and_accept() with TCPConnection already initialized");
    }

    _initialize_TCP(c_tcp);               // ① 构造 TCPConnection，注册四条 Rule
    _datagram_adapter.config_mut() = c_ad;   // ② 配置本端地址（监听端口）
    _datagram_adapter.set_listening(true);   // ③ 进入监听模式，接受任意来源的 SYN

    cerr << "DEBUG: Listening for incoming connection... ";
    // ④ 阻塞直到三次握手完成（LISTEN/SYN_RCVD/SYN_SENT 三个过渡状态全部离开）
    _tcp_loop([&] {
        const auto s = _tcp->state();
        return (s == TCPState::State::LISTEN or s == TCPState::State::SYN_RCVD or s == TCPState::State::SYN_SENT);
    });
    cerr << "new connection from " << _datagram_adapter.config().destination.to_string() << ".\n";

    // ⑤ 握手完成，启动后台线程
    _tcp_thread = thread(&TCPSpongeSocket::_tcp_main, this);
}

template <typename AdaptT>
void TCPSpongeSocket<AdaptT>::_tcp_main() {
    try {
        if (not _tcp.has_value()) {
            throw runtime_error("no TCP");
        }
        _tcp_loop([] { return true; });
        shutdown(SHUT_RDWR);
        if (not _tcp.value().active()) {
            cerr << "DEBUG: TCP connection finished "
                 << (_tcp.value().state() == TCPState::State::RESET ? "uncleanly" : "cleanly.\n");
        }
        _tcp.reset();
    } catch (const exception &e) {
        cerr << "Exception in TCPConnection runner thread: " << e.what() << "\n";
        throw e;
    }
}

//! Specialization of TCPSpongeSocket for TCPOverUDPSocketAdapter
template class TCPSpongeSocket<TCPOverUDPSocketAdapter>;

//! Specialization of TCPSpongeSocket for TCPOverIPv4OverTunFdAdapter
template class TCPSpongeSocket<TCPOverIPv4OverTunFdAdapter>;

//! Specialization of TCPSpongeSocket for LossyTCPOverUDPSocketAdapter
template class TCPSpongeSocket<LossyTCPOverUDPSocketAdapter>;

//! Specialization of TCPSpongeSocket for LossyTCPOverIPv4OverTunFdAdapter
template class TCPSpongeSocket<LossyTCPOverIPv4OverTunFdAdapter>;

CS144TCPSocket::CS144TCPSocket() : TCPOverIPv4SpongeSocket(TCPOverIPv4OverTunFdAdapter(TunFD("tun144"))) {}

void CS144TCPSocket::connect(const Address &address) {
    TCPConfig tcp_config;
    tcp_config.rt_timeout = 100;

    FdAdapterConfig multiplexer_config;
    multiplexer_config.source = {"169.254.144.9", to_string(uint16_t(random_device()()))};
    multiplexer_config.destination = address;

    TCPOverIPv4SpongeSocket::connect(tcp_config, multiplexer_config);
}
