#ifndef SPONGE_LIBSPONGE_TCP_SPONGE_SOCKET_HH
#define SPONGE_LIBSPONGE_TCP_SPONGE_SOCKET_HH

#include "byte_stream.hh"
#include "eventloop.hh"
#include "fd_adapter.hh"
#include "file_descriptor.hh"
#include "tcp_config.hh"
#include "tcp_connection.hh"
#include "tcp_over_ip.hh"
#include "tuntap_adapter.hh"

#include <atomic>
#include <cstdint>
#include <optional>
#include <thread>
#include <vector>

// ============================================================================
// TCPSpongeSocket —— 整个协议栈的"总装"，连接所有层次的核心类
//
// 【整体架构图】
//
//   应用线程                          TCP 后台线程（_tcp_thread）
//   ──────────                        ──────────────────────────
//   tcp_socket.write(data)            EventLoop::wait_next_event()
//        │                                    │
//        ▼                          ┌─────────┼─────────┐
//   LocalStreamSocket ←──管道──────► Rule1    Rule2  Rule3  Rule4
//   (socket pair 一端)               收包    写缓冲  读缓冲  发包
//                                        │
//                                   TCPConnection（状态机）
//                                   ├── TCPSender
//                                   │     └── ByteStream（出方向）
//                                   └── TCPReceiver
//                                         └── StreamReassembler
//                                               └── ByteStream（入方向）
//                                        │
//                                   AdaptT（适配器）
//                                   ├── TCPOverUDPSocketAdapter → UDPSocket → OS 内核
//                                   └── TCPOverIPv4OverTunFdAdapter → TunFD → /dev/net/tun → OS 内核
//
// 【双线程模型】
//   - 应用线程：调用 read()/write()，通过 Unix 域 socket 对（socketpair）与 TCP 线程交换数据
//   - TCP 后台线程：运行事件循环 _tcp_loop()，驱动 TCPConnection 状态机，收发网络包
//   两线程通过内核 socketpair 解耦，互不直接访问对方的数据结构，天然线程安全
//
// 【模板参数 AdaptT】
//   决定底层传输方式：
//   - TCPOverUDPSocketAdapter   → TCP 报文段封装进 UDP，走 OS UDP 栈
//   - TCPOverIPv4OverTunFdAdapter → TCP 报文段封装进 IPv4，通过 TUN 虚拟网卡注入内核
// ============================================================================

//! Multithreaded wrapper around TCPConnection that approximates the Unix sockets API
template <typename AdaptT>
class TCPSpongeSocket : public LocalStreamSocket {
  private:
    // ── 应用线程 ↔ TCP线程 之间的数据管道 ──────────────────────────────────
    // socketpair() 创建一对互联的 Unix 域套接字：
    //   - 父类 LocalStreamSocket 那一端暴露给应用层（用户 read/write）
    //   - _thread_data 这一端由 TCP 后台线程持有，读取应用数据写入发送缓冲，
    //     或将接收缓冲的数据写回给应用
    LocalStreamSocket _thread_data;

    // ── 底层传输适配器 ────────────────────────────────────────────────────
    // 模板参数，决定 TCP 报文段最终如何发送到网络：
    //   - TCPOverUDPSocketAdapter：序列化 TCPSegment → UDP payload → OS UDP 栈
    //   - TCPOverIPv4OverTunFdAdapter：封装 TCP in IPv4 → TUN 虚拟网卡 → OS 网络栈
    AdaptT _datagram_adapter;

    //! 初始化 TCPConnection 并向事件循环注册四条 I/O 规则（见 tcp_sponge_socket.cc）
    void _initialize_TCP(const TCPConfig &config);

    // ── TCP 状态机实例 ────────────────────────────────────────────────────
    // 用 optional 包装，便于在 connect/listen 时才构造，连接结束后 reset()
    std::optional<TCPConnection> _tcp{};

    // ── 事件循环 ──────────────────────────────────────────────────────────
    // 底层用 poll(2) 监听多个 fd，任何 fd 就绪就触发对应回调
    // 这是整个异步 I/O 的驱动核心
    EventLoop _eventloop{};

    //! 在条件为真时持续运行事件循环（connect 握手期间、_tcp_main 主循环中使用）
    void _tcp_loop(const std::function<bool()> &condition);

    //! TCP 后台线程的入口函数，运行事件循环直到连接关闭
    void _tcp_main();

    //! TCP 后台线程句柄，析构时 join()
    std::thread _tcp_thread{};

    //! 委托构造函数：由 socketpair() 结果和适配器构建完整对象
    TCPSpongeSocket(std::pair<FileDescriptor, FileDescriptor> data_socket_pair, AdaptT &&datagram_interface);

    std::atomic_bool _abort{false};       //!< 应用线程强制终止 TCP 线程的标志（析构时使用）
    bool _inbound_shutdown{false};        //!< 入方向（接收）是否已通知应用层关闭
    bool _outbound_shutdown{false};       //!< 出方向（发送）是否已触发 end_input_stream
    bool _fully_acked{false};             //!< 已发送的数据是否全部被对端 ACK（调试用）

  public:
    //! 构造：传入已创建好的底层适配器（拥有所有权，move 进来）
    explicit TCPSpongeSocket(AdaptT &&datagram_interface);

    //! 阻塞等待 TCP 连接彻底关闭（四次挥手完成）后返回
    void wait_until_closed();

    //! 主动发起连接（三次握手），握手完成前阻塞，完成后启动后台线程
    void connect(const TCPConfig &c_tcp, const FdAdapterConfig &c_ad);

    //! 被动监听并接受一个连接，握手完成前阻塞，完成后启动后台线程
    void listen_and_accept(const TCPConfig &c_tcp, const FdAdapterConfig &c_ad);

    //! 析构时若连接未关闭，发送 RST 强制终止
    ~TCPSpongeSocket();

    //! 禁止拷贝和移动：对象同时被两个线程使用，移动语义不安全
    //!@{
    TCPSpongeSocket(const TCPSpongeSocket &) = delete;
    TCPSpongeSocket(TCPSpongeSocket &&) = delete;
    TCPSpongeSocket &operator=(const TCPSpongeSocket &) = delete;
    TCPSpongeSocket &operator=(TCPSpongeSocket &&) = delete;
    //!@}

    //! 以下父类方法在此语义下无意义，删除避免误用
    //!@{
    void bind(const Address &address) = delete;
    Address local_address() const = delete;
    Address peer_address() const = delete;
    void set_reuseaddr() = delete;
    //!@}
};

// ── 四个常用别名，覆盖两种传输路径 × 是否模拟丢包 ───────────────────────
// UDP 路径（开发/测试用，不需要 root 权限，TCP 报文装进 UDP payload）
using TCPOverUDPSpongeSocket      = TCPSpongeSocket<TCPOverUDPSocketAdapter>;
using LossyTCPOverUDPSpongeSocket = TCPSpongeSocket<LossyTCPOverUDPSocketAdapter>;
// TUN 路径（更接近真实场景，TCP 报文装进 IPv4，通过 TUN 虚拟网卡进内核）
using TCPOverIPv4SpongeSocket      = TCPSpongeSocket<TCPOverIPv4OverTunFdAdapter>;
using LossyTCPOverIPv4SpongeSocket = TCPSpongeSocket<LossyTCPOverIPv4OverTunFdAdapter>;

//! \class TCPSpongeSocket
//! This class involves the simultaneous operation of two threads.
//!
//! One, the "owner" or foreground thread, interacts with this class in much the
//! same way as one would interact with a TCPSocket: it connects or listens, writes to
//! and reads from a reliable data stream, etc. Only the owner thread calls public
//! methods of this class.
//!
//! The other, the "TCPConnection" thread, takes care of the back-end tasks that the kernel would
//! perform for a TCPSocket: reading and parsing datagrams from the wire, filtering out
//! segments unrelated to the connection, etc.
//!
//! There are a few notable differences between the TCPSpongeSocket and TCPSocket interfaces:
//!
//! - a TCPSpongeSocket can only accept a single connection
//! - listen_and_accept() is a blocking function call that acts as both [listen(2)](\ref man2::listen)
//!   and [accept(2)](\ref man2::accept)
//! - if TCPSpongeSocket is destructed while a TCP connection is open, the connection is
//!   immediately terminated with a RST (call `wait_until_closed` to avoid this)

//! Helper class that makes a TCPOverIPv4SpongeSocket behave more like a (kernel) TCPSocket
class CS144TCPSocket : public TCPOverIPv4SpongeSocket {
  public:
    CS144TCPSocket();
    void connect(const Address &address);
};

#endif  // SPONGE_LIBSPONGE_TCP_SPONGE_SOCKET_HH
