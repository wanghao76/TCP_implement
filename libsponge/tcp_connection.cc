#include "tcp_connection.hh"

#include <iostream>
#include <numeric>

// ===== TCP 连接（TCPConnection）的实现 =====
//
// 这是整个 TCP 协议栈的最顶层模块，把 Sender 和 Receiver 组装起来，
// 对外提供完整的 TCP 端点功能。
//
// 核心设计思想：TCPConnection 本身不实现任何传输逻辑，
// 它只是一个"调度员"——把事件分发给 Sender/Receiver，
// 再把它们的输出组装成完整的 TCP 报文段发到网络上。
//
// 五个外部驱动事件：
//   connect()          → 应用层发起连接
//   write(data)        → 应用层写入数据
//   end_input_stream() → 应用层关闭写入
//   segment_received() → 网络层收到报文段
//   tick()             → 操作系统通知时间流逝

template <typename... Targs>
void DUMMY_CODE(Targs &&... /* unused */) {}

using namespace std;

// ===== 简单的状态查询函数 =====

// 发送字节流的剩余容量
size_t TCPConnection::remaining_outbound_capacity() const { return _sender.stream_in().remaining_capacity();}

// 在途字节数（已发送未确认）
size_t TCPConnection::bytes_in_flight() const { return _sender.bytes_in_flight(); }

// 未重组字节数（在 Reassembler 暂存区中）
size_t TCPConnection::unassembled_bytes() const { return _receiver.unassembled_bytes(); }

// 距离上次收到报文段过了多少毫秒
size_t TCPConnection::time_since_last_segment_received() const { return _time_since_last_segment_received;}

// 连接是否活跃
bool TCPConnection::active() const { return _isactive; }

// ===== segment_received：收到网络报文段 =====
//
// 这是最复杂的函数，处理来自对方的所有类型的报文段。
// 流程：
//   1. 连接不活跃则忽略
//   2. 重置计时器（证明对方还活着）
//   3. RST 检查：收到 RST → 异常关闭
//   4. 交给 Receiver 处理（提取数据、更新 ackno）
//   5. 特殊情况：被动打开（对方先发 SYN 来，我们还没发 SYN）
//   6. 如果有 ACK，交给 Sender 处理（更新窗口、释放在途报文段）
//   7. 保活应答：如果对方发了占序列号的数据，而我们没有数据要回，发空 ACK
//   8. keep-alive 探测响应：对方发了一个 seqno = ackno-1 的空报文段
//   9. 发送所有待发报文段
//  10. 检查是否可以正常关闭
void TCPConnection::segment_received(const TCPSegment &seg) {
    // 连接已关闭，忽略一切
    if(!_isactive) return;

    // 收到报文段 → 重置计时器（用于 TIME_WAIT 判断）
    _time_since_last_segment_received = 0;

    // 收到 RST → 立即异常关闭连接（不需要回复）
    if(seg.header().rst){
        unclean_shutdown();
        return;
    }

    // 把报文段交给 Receiver（提取数据、处理 SYN/FIN、重组）
    _receiver.segment_received(seg);

    // 特殊情况：被动打开（Simultaneous Open 或 Server 端）
    // 对方发来了 SYN（Receiver 进入 SYN_RECV），但我们的 Sender 还没发过 SYN
    // → 需要发送我们自己的 SYN（调用 connect 触发 fill_window 发 SYN）
    if(TCPState::state_summary(_receiver) == TCPReceiverStateSummary::SYN_RECV && 
        TCPState::state_summary(_sender) == TCPSenderStateSummary::CLOSED){
            connect();
            return;
    }

    // 如果报文段带有 ACK，把 ackno 和窗口大小交给 Sender 处理
    // Sender 会据此释放已确认的在途报文段，并尝试发送更多数据
    if(seg.header().ack)
        _sender.ack_recei  ved(seg.header().ackno, seg.header().win);
    
    // 保活应答：如果对方发了占序列号空间的数据（data/SYN/FIN），
    // 而 Sender 恰好没有数据要发，也要回一个空 ACK 表示"我收到了"
    if(seg.length_in_sequence_space() > 0 && _sender.segments_out().empty())
        _sender.send_empty_segment();
    
    // keep-alive 探测响应：
    // 对方发了一个 seqno == ackno - 1 的空报文段来探测我们是否还活着
    // 即使它不携带数据，我们也需要回复一个 ACK
    if(_receiver.ackno().has_value() && seg.length_in_sequence_space() == 0 &&
        seg.header().seqno == _receiver.ackno().value() - 1){
            _sender.send_empty_segment();
        }
    
    // 把 Sender 输出的报文段附加 ACK 信息后放入最终发送队列
    send_segment();

    // 检查是否满足正常关闭条件
    clean_shutdown();
}

// ===== write：应用层写入数据 =====
//
// 应用层调用此函数往 TCP 连接中写入数据。
// 流程：写入 Sender 的字节流 → 触发 fill_window 构造报文段 → 发送
size_t TCPConnection::write(const string &data) {
    if(!_isactive || data.empty())
        return 0;
    
    // 写入 Sender 内部的 ByteStream
    size_t len = _sender.stream_in().write(data);
    // 触发 Sender 构造报文段
    _sender.fill_window();
    // 附加 ACK 信息并放入发送队列
    send_segment();
    return len;
}

// ===== tick：时钟驱动 =====
//
// 操作系统定期调用，通知时间流逝。
// 流程：
//   1. 通知 Sender（检查重传定时器是否超时）
//   2. 更新"距上次收到报文段"的计时器
//   3. 如果连续重传次数超过阈值 → 发 RST，异常关闭（认为连接已死）
//   4. 发送 Sender 可能产生的重传报文段
//   5. 检查是否满足正常关闭条件（TIME_WAIT 可能到期）
void TCPConnection::tick(const size_t ms_since_last_tick) {
    if(!active())
        return;
    
    // 通知 Sender 时间流逝（可能触发超时重传）
    _sender.tick(ms_since_last_tick);
    // 更新连接层面的计时器
    _time_since_last_segment_received += ms_since_last_tick;
    
    // 连续重传次数超过上限（默认 8 次）→ 连接已死，发 RST 终止
    if(_sender.consecutive_retransmissions() > TCPConfig::MAX_RETX_ATTEMPTS){
        send_rst_segment();
        unclean_shutdown();
        return;
    }

    // 发送 Sender 可能产生的重传报文段
    send_segment();
    // TIME_WAIT 可能到期，检查是否可以正常关闭
    clean_shutdown();
}

// ===== end_input_stream：应用层关闭写入端 =====
//
// 应用层声明"我不再写入数据了"，这会触发 Sender 发送 FIN
void TCPConnection::end_input_stream() {
    // 关闭 Sender 内部 ByteStream 的写入端
    _sender.stream_in().end_input();
    // 触发 Sender 构造 FIN 报文段
    _sender.fill_window();
    // 附加 ACK 信息并发送
    send_segment();
}

// ===== connect：主动发起连接 =====
//
// 触发 Sender 发送 SYN 报文段（TCP 三次握手第一步）
void TCPConnection::connect() {
    _sender.fill_window();  // Sender 处于 CLOSED 状态时，fill_window 会发 SYN
    send_segment();
}

// ===== send_segment：从 Sender 取报文段，附加 ACK 信息，放入最终队列 =====
//
// 这是 Sender 和 Connection 之间的桥梁：
//   Sender 只负责构造报文段（设置 seqno、payload、SYN/FIN）
//   Connection 负责在上面"盖章"——附加 Receiver 的 ACK 信息（ackno、window_size）
//   然后放入 _segments_out，等待操作系统取走发到网络上
void TCPConnection::send_segment() {
    while(!_sender.segments_out().empty()){
        // 从 Sender 的输出队列取出一个报文段
        TCPSegment seg = _sender.segments_out().front();
        _sender.segments_out().pop();

        // 如果 Receiver 已经有了 ackno（即已收到对方的 SYN），
        // 就在报文段上附加 ACK 信息
        if(_receiver.ackno().has_value()){
            seg.header().ack = true;
            seg.header().ackno = _receiver.ackno().value();
            // window_size 是 16 位字段，需要确保不溢出
            seg.header().win = (_receiver.window_size() <= numeric_limits<uint16_t>::max()) ? 
                                                            _receiver.window_size() : numeric_limits<uint16_t>::max();
        }

        // 放入最终发送队列
        _segments_out.push(seg);
    }
}

// ===== send_rst_segment：发送 RST 报文段 =====
//
// 用于异常终止连接。构造一个带 RST 标志的报文段。
// 先尝试 fill_window（可能已有数据要发），如果没有就造一个空包，
// 然后在报文段上设置 RST 标志。
void TCPConnection::send_rst_segment()
{
    _sender.fill_window();
    if(_sender.segments_out().empty()){
        _sender.send_empty_segment();
        return;
    }

    TCPSegment seg = _sender.segments_out().front();
    _sender.segments_out().pop();
    // 附加 ACK 信息（即使是 RST 包，也应该带上 ACK 让对方知道我们收到了什么）
    if(_receiver.ackno().has_value()){
        seg.header().ack = true;
        seg.header().ackno = _receiver.ackno().value();
        seg.header().win = (_receiver.window_size() <= numeric_limits<uint16_t>::max()) ? 
                                                _receiver.window_size() : numeric_limits<uint16_t>::max();
    }
    seg.header().rst = true;

    _segments_out.push(seg);
}

// ===== clean_shutdown：检查是否满足正常关闭条件 =====
//
// TCP 的正常关闭（四次挥手）分两种角色：
//
// 1. 被动关闭方（对方先发 FIN）：
//    Receiver 已经收完（input_ended），但 Sender 还没关闭（!eof）
//    → 不需要 linger（因为对方已经知道我们收到了它的所有数据）
//    → 设置 _linger_after_streams_finish = false
//
// 2. 主动关闭方（我们先发 FIN）：
//    当 Sender FIN_ACKED 且 Receiver FIN_RECV 时（双方都传完了）：
//    - 如果 linger=false → 立即关闭
//    - 如果 linger=true → 等待 10 * rt_timeout 毫秒后关闭（TIME_WAIT）
//      TIME_WAIT 的目的：防止我们最后的 ACK 丢失，
//      如果对方没收到 ACK 会重传 FIN，我们需要还能回复
void TCPConnection::clean_shutdown()
{
    // 条件1：对方的流已经结束，但我们的流还没结束 → 被动关闭方，不需要 linger
    if(_receiver.stream_out().input_ended() && !_sender.stream_in().eof()){
        _linger_after_streams_finish = false;
    }
    // 条件2：双方都传完了（Sender FIN 已确认 + Receiver FIN 已收到）
    else if(TCPState::state_summary(_sender) == TCPSenderStateSummary::FIN_ACKED && 
            TCPState::state_summary(_receiver) == TCPReceiverStateSummary::FIN_RECV){
                // 不需要 linger → 立即关闭
                // 需要 linger 但等待时间已到 → 也关闭
                if(!_linger_after_streams_finish || _time_since_last_segment_received >= 10 * _cfg.rt_timeout)
                    _isactive = false;
            }
}

// ===== unclean_shutdown：异常关闭 =====
//
// 收到 RST 或连续重传超限时调用。
// 标记两端的字节流为 error 状态，连接立即变为不活跃。
void TCPConnection::unclean_shutdown()
{
    _sender.stream_in().set_error();
    _receiver.stream_out().set_error();
    _isactive = false;
}

// ===== 析构函数 =====
//
// 如果 TCPConnection 对象被销毁时连接仍然活跃（没有正常关闭），
// 发送 RST 报文段通知对方，然后异常关闭。
// 这是一种安全措施，防止资源泄漏。
TCPConnection::~TCPConnection() {
    try {
        if (active()) {
            cerr << "Warning: Unclean shutdown of TCPConnection\n";

            send_rst_segment();
            unclean_shutdown();
        }
    } catch (const exception &e) {
        std::cerr << "Exception destructing TCP FSM: " << e.what() << std::endl;
    }
}
