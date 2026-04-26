#include "tcp_sender.hh"

#include "tcp_config.hh"

#include <random>

// ===== TCP 发送器（TCPSender）的实现 =====
//
// 核心职责：
//   1. 从 ByteStream 读取数据，构造 TCP 报文段，尽可能填满接收方窗口
//   2. 跟踪在途报文段（已发未确认），超时则重传
//   3. 处理接收方返回的 ACK，释放已确认的报文段
//
// 三个驱动函数的调用时机：
//   fill_window()  → 有数据可发、或窗口更新时调用
//   ack_received() → 收到对方的 ACK 时调用
//   tick()         → 时钟中断时调用（检查超时重传）

template <typename... Targs>
void DUMMY_CODE(Targs &&... /* unused */) {}

using namespace std;

// 构造函数：初始化 ISN（随机或指定）、RTO 基准值、输入字节流
TCPSender::TCPSender(const size_t capacity, const uint16_t retx_timeout, const std::optional<WrappingInt32> fixed_isn)
    : _isn(fixed_isn.value_or(WrappingInt32{random_device()()}))
    , _initial_retransmission_timeout{retx_timeout}
    , _stream(capacity) {}

// 在途字节数 = 已发送的最大序列号 - 已确认到的序列号
// 即：发出去了但对方还没确认的数据量（包括 SYN/FIN 占位）
uint64_t TCPSender::bytes_in_flight() const { return _next_seqno - _last_ackno; }

// ===== fill_window：核心发送逻辑 =====
//
// 尽可能多地构造报文段，填满接收方的窗口。
//
// 发送器的隐式状态机在这里体现：
//   CLOSED → 发 SYN
//   SYN_SENT → 等待确认，什么都不做
//   SYN_ACKED → 正常发送数据，可能附带 FIN
//   FIN_SENT → 等待确认
void TCPSender::fill_window() { 
    TCPSegment seg;

    // 【状态：CLOSED】还没发过任何东西，先发 SYN 建立连接
    if (next_seqno_absolute() == 0) {
        seg.header().syn = true;
        send_segment(seg);
        return;
    }
    // 【状态：SYN_SENT】SYN 已发送但还没被确认（所有已发字节都在途）
    // 此时不能发送任何数据，必须等 SYN 被确认后才能继续
    else if (next_seqno_absolute() > 0 && next_seqno_absolute() == bytes_in_flight()) {
        return;
    }

    // 【状态：SYN_ACKED 或更后】正常数据传输阶段

    // 窗口大小处理：如果接收方通告窗口为 0，按 1 来处理
    // 这是 TCP 的"零窗口探测"机制：即使窗口为 0，也发一个字节去探测
    // 这样当接收方窗口重新打开时，发送方能及时知道
    uint16_t cur_win = _last_win == 0 ? 1 : _last_win;

    // 剩余窗口 = 当前窗口大小 - 在途字节数
    // 循环发送，直到窗口填满或没有数据可发
    size_t remaining_win = cur_win - bytes_in_flight();
    while ((remaining_win = cur_win - bytes_in_flight())) {
        // 情况1：ByteStream 还没结束（还有数据可读，或者可能还会写入更多数据）
        if (!stream_in().eof() && next_seqno_absolute() > bytes_in_flight()) {
            // 每个报文段的载荷不能超过 MAX_PAYLOAD_SIZE（通常 1452 字节）
            // 也不能超过剩余窗口大小
            size_t payload_size = min(TCPConfig::MAX_PAYLOAD_SIZE, remaining_win);
            seg.payload() = Buffer(stream_in().read(payload_size));

            // 如果读完后 ByteStream 到了 EOF，并且窗口还有空间放下 FIN
            // 就顺便在这个报文段上捎带 FIN（节省一个报文段）
            if (stream_in().eof() && seg.length_in_sequence_space() < remaining_win)
                seg.header().fin = true;

            // 如果既没读到数据、也没有 SYN/FIN，就没必要发空包
            if (seg.length_in_sequence_space() == 0)
                return;

            send_segment(seg);
        }
        // 情况2：ByteStream 已经 EOF（上层写完了所有数据）
        else if (stream_in().eof()) {
            // 检查 FIN 是否已经发过：
            //   stream_in().bytes_written() + 2 = SYN(1) + 所有数据 + FIN(1) 的总序列号数
            //   如果 _next_seqno 还没到这个值，说明 FIN 还没发
            if (next_seqno_absolute() < stream_in().bytes_written() + 2) {
                seg.header().fin = true;
                send_segment(seg);
                return;
            } else
                // FIN 已经发过了，什么都不做
                return;
        }
    }
}

// ===== ack_received：处理收到的确认 =====
//
// 接收方告诉我们：它已经收到了 ackno 之前的所有数据，窗口大小为 window_size。
//
// 处理流程：
//   1. 转换 ackno 为绝对序列号
//   2. 合法性检查（不能确认还没发过的数据）
//   3. 如果有新的确认进展，清除已确认的在途报文段
//   4. 重置重传计数器和 RTO（因为网络恢复正常了）
//   5. 更新窗口大小，尝试继续填满窗口
void TCPSender::ack_received(const WrappingInt32 ackno, const uint16_t window_size) {
    // 将 32 位回绕 ackno 转为 64 位绝对序列号
    uint64_t abs_ack = unwrap(ackno, _isn, _last_ackno);

    // 不能确认还没发出去的数据（无效 ACK，忽略）
    if (abs_ack > _next_seqno)
        return;

    // 如果 ACK 确认了新的数据（abs_ack 前进了）
    if (abs_ack > _last_ackno) {
        _last_ackno = abs_ack;

        // 从在途队列头部开始，弹出所有已被完全确认的报文段
        // 判断条件：报文段的起始序列号 + 长度 <= ackno（即整个段都被确认了）
        while (!_outstanding_seg.empty()) {
            const TCPSegment &seg = _outstanding_seg.front();
            if (seg.header().seqno.raw_value() + seg.length_in_sequence_space() <= ackno.raw_value())
                _outstanding_seg.pop();
            else
                break;
        }

        // 收到了新的有效 ACK，说明网络正常，重置重传相关状态：
        //   - 连续重传计数归零
        //   - RTO 恢复为初始值（取消之前的指数退避）
        _retransmission_count = 0;
        _RTO = _initial_retransmission_timeout;

        // 如果还有在途报文段，重启定时器（为下一个最早的报文段计时）
        // 如果所有报文段都已确认，停止定时器
        if (!_outstanding_seg.empty())
            _timer.start(_RTO);
        else
            _timer.stop();
    }

    // 更新窗口大小，然后尝试利用新窗口发送更多数据
    _last_win = window_size;
    fill_window();
}

// ===== tick：时钟驱动，检查超时重传 =====
//
// 每隔一段时间被调用一次，传入经过的毫秒数。
//
// 如果定时器超时且有在途报文段：
//   1. 重传最早的在途报文段（队首）
//   2. 如果窗口 > 0，执行指数退避（连续重传计数+1，RTO翻倍）
//      窗口为 0 时不退避（因为对方只是没空间，不是网络拥塞）
//   3. 重启定时器
void TCPSender::tick(const size_t ms_since_last_tick) {
    _timer.tick(ms_since_last_tick);

    if (!_outstanding_seg.empty() && _timer.is_expired()) {
        // 重传最早的在途报文段（放回发送队列）
        _segments_out.push(_outstanding_seg.front());

        // 指数退避：仅在窗口 > 0 时执行
        // 窗口为 0 说明接收方暂时没空间，不是网络问题，不需要退避
        if (_last_win > 0) {
            _retransmission_count++;
            _RTO *= 2;  // RTO 加倍（指数退避）
        }

        // 用新的 RTO 重启定时器
        _timer.start(_RTO);
    } else if (_outstanding_seg.empty())
        // 没有在途报文段了，停止定时器
        _timer.stop();
}

// 返回连续重传次数（TCPConnection 用这个判断是否要放弃连接）
unsigned int TCPSender::consecutive_retransmissions() const { return _retransmission_count; }

// ===== send_segment：内部辅助函数，发送一个报文段 =====
//
// 1. 设置报文段的序列号为当前 _next_seqno
// 2. 更新 _next_seqno（加上这个报文段在序列号空间中的长度）
// 3. 放入发送队列 _segments_out（等待 TCPConnection 取走发到网络上）
// 4. 放入在途队列 _outstanding_seg（用于超时重传）
// 5. 如果定时器没在运行，启动它
void TCPSender::send_segment(TCPSegment &seg) {
    seg.header().seqno = next_seqno();
    _next_seqno += seg.length_in_sequence_space();
    _segments_out.push(seg);
    _outstanding_seg.push(seg);

    if (!_timer.is_start()) {
        _timer.start(_RTO);
    }
}

// ===== send_empty_segment：发送空报文段 =====
// 不携带任何数据（SYN/FIN/payload 都没有），不占序列号空间
// 不放入在途队列（因为不需要确认）
// 用途：发送纯 ACK、RST 等控制报文段
void TCPSender::send_empty_segment() {
    TCPSegment seg;
    seg.header().seqno = next_seqno();
    _segments_out.push(seg);
}
