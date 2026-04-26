#include "tcp_receiver.hh"

// ===== TCP 接收器（TCPReceiver）的实现 =====
//
// 核心职责：
//   1. 接收 TCP 报文段，提取数据，转换序列号，交给 StreamReassembler
//   2. 计算 ackno 和 window_size 反馈给发送方
//
// ===== TCPReceiver 的状态机 =====
//
// TCPReceiver 虽然没有显式定义状态变量，但通过 _syn 和 stream 的状态
// 隐式地实现了以下 4 个状态：
//
//   ┌─────────┐  收到 SYN   ┌──────────┐  收到 FIN 且重组完  ┌──────────┐
//   │  LISTEN  │───────────▶│ SYN_RECV │────────────────────▶│ FIN_RECV │
//   └─────────┘             └──────────┘                     └──────────┘
//        │                       │
//        │    stream.error()     │  stream.error()
//        ▼                       ▼
//   ┌─────────┐             ┌─────────┐
//   │  ERROR  │             │  ERROR  │
//   └─────────┘             └─────────┘
//
// 状态判断条件（没有额外的状态变量，完全靠已有字段推断）：
//   LISTEN:    _syn == false                          （还没收到 SYN）
//   SYN_RECV:  _syn == true && !stream_out().input_ended()  （已收到 SYN，数据还没全到）
//   FIN_RECV:  _syn == true && stream_out().input_ended()   （FIN 已收到且全部数据重组完毕）
//   ERROR:     stream_out().error() == true            （流发生了错误）

template <typename... Targs>
void DUMMY_CODE(Targs &&... /* unused */) {}

using namespace std;

// ===== 核心函数：segment_received =====
// 每收到一个 TCP 报文段就调用一次，处理流程：
//
//   1. 如果还没收到过 SYN：
//      - 如果当前报文段不是 SYN → 直接丢弃，不处理
//      - 如果是 SYN → 记录 ISN，标记已收到 SYN，提取数据交给重组器
//
//   2. 如果已经收到过 SYN：
//      - 把 32 位回绕序列号（seqno）转换成 64 位绝对序列号（abs_seqno）
//      - 再把绝对序列号 -1 转换成流索引（因为 SYN 占了第 0 个绝对序列号）
//      - 将数据和流索引交给 StreamReassembler 处理
void TCPReceiver::segment_received(const TCPSegment &seg) {
    // 【状态：LISTEN】还没收到 SYN，等待连接建立
    if (!_syn) {
        // 如果当前报文段也不是 SYN，直接忽略
        // （TCP 规定：在建立连接之前，不接受任何数据）
        // 【留在 LISTEN 状态】
        if (!seg.header().syn)
            return;

        // 收到了 SYN！记录初始序列号（ISN），标记连接已建立
        // 【状态转移：LISTEN → SYN_RECV】
        _isn = seg.header().seqno;
        _syn = seg.header().syn;

        // SYN 报文段可能同时携带数据和 FIN
        // 流索引从 0 开始（SYN 本身不算数据，但占一个序列号）
        // 如果同时带了 FIN 且数据全部重组完毕，会在 reassembler 内部触发 end_input
        // 【可能直接跳到 FIN_RECV 状态（如果 SYN+FIN 同时到达且无其他数据）】
        _reassembler.push_substring(seg.payload().copy(), 0, seg.header().fin);
        return;
    }

    // 【状态：SYN_RECV】已经收到过 SYN，正常接收数据阶段
    // 第1步：序列号转换
    //   seqno（32位回绕） → abs_seqno（64位绝对）
    //   用 unwrap() 函数，以 _isn 为基准，以 first_unassembled 为检查点
    //   检查点的作用：32位序列号会回绕，同一个 seqno 对应无数个 abs_seqno，
    //   选离检查点最近的那个
    uint64_t abs_seqno = unwrap(seg.header().seqno, _isn, _reassembler.first_unassembled());

    // 第2步：绝对序列号 → 流索引
    //   abs_seqno - 1 就是流索引（减去 SYN 占的那个序列号）
    //   然后交给重组器处理（重组器内部会处理乱序、重叠等情况）
    //   如果 seg 携带 FIN 且全部数据重组完毕 → reassembler 会调用 end_input()
    //   【状态转移：SYN_RECV → FIN_RECV（当 FIN 被成功重组时）】
    _reassembler.push_substring(seg.payload().copy(), abs_seqno - 1, seg.header().fin);
}

// ===== ackno：计算确认号 =====
// 告诉发送方：我期望收到的下一个字节的序列号
//
// 计算公式：
//   _ackno = first_unassembled（流索引）+ 1（SYN 占一个序列号）
//   如果流已结束（FIN 已被接收并处理），再 +1（FIN 也占一个序列号）
//   最后用 wrap() 转换回 32 位回绕序列号
optional<WrappingInt32> TCPReceiver::ackno() const {
    // 【LISTEN 状态】还没收到 SYN，返回空——没有连接就没有确认号
    if (!_syn)
        return std::nullopt;

    // 【SYN_RECV 状态】
    // first_unassembled = 已重组的数据量（即流索引中下一个期望的位置）
    // +1 是因为 SYN 占了一个序列号（abs_seqno=0 对应 SYN，不对应数据）
    uint64_t _ackno = _reassembler.first_unassembled() + 1;

    // 【FIN_RECV 状态】如果 ByteStream 的输入已结束，说明 FIN 已经被成功重组
    // FIN 也占一个序列号，所以再 +1
    if (_reassembler.stream_out().input_ended())
        _ackno += 1;

    // 把 64 位绝对序列号转回 32 位回绕序列号
    return wrap(_ackno, _isn);
}

// ===== window_size：计算窗口大小 =====
// 告诉发送方：我还能接收多少字节
// = first_unacceptable - first_unassembled
// 也就是：ByteStream 的剩余容量（已重组但未被读走的数据越多，窗口越小）
size_t TCPReceiver::window_size() const { return _reassembler.first_unacceptable() - _reassembler.first_unassembled(); }
