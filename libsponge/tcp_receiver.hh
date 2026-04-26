#ifndef SPONGE_LIBSPONGE_TCP_RECEIVER_HH
#define SPONGE_LIBSPONGE_TCP_RECEIVER_HH

#include "byte_stream.hh"
#include "stream_reassembler.hh"
#include "tcp_segment.hh"
#include "wrapping_integers.hh"

#include <optional>

//! \brief TCP 接收器（TCPReceiver）
//!
//! 在 TCP 协议中，接收器负责三件事：
//!   1. 接收 TCP 报文段（segment），从中提取数据，交给 StreamReassembler 重组
//!   2. 计算并告知对方"确认号"（ackno）：我期望收到的下一个字节的序列号
//!   3. 计算并告知对方"窗口大小"（window_size）：我还能接收多少字节
//!
//! 核心难点：TCP 序列号的转换
//!   TCP 使用 32 位的"回绕序列号"（seqno），从一个随机的初始序列号（ISN）开始
//!   而 StreamReassembler 使用 64 位的"流索引"（stream index），从 0 开始
//!   TCPReceiver 需要在两者之间做转换
//!
//!   三种编号的关系：
//!   ┌──────────────┬───────────────────────────────────────────┐
//!   │              │  SYN        数据字节               FIN     │
//!   ├──────────────┼───────────────────────────────────────────┤
//!   │  seqno       │  ISN    ISN+1  ISN+2  ...  ISN+n  ISN+n+1 │
//!   │ (32位,回绕)   │                                          │
//!   ├──────────────┼───────────────────────────────────────────┤
//!   │ abs seqno    │   0      1      2     ...   n      n+1   │
//!   │ (64位,绝对)   │                                          │
//!   ├──────────────┼───────────────────────────────────────────┤
//!   │ stream index │  无      0      1     ...  n-1      无    │
//!   │ (64位,流索引) │ SYN不占  │←     实际数据    →│     FIN不占 │
//!   └──────────────┴───────────────────────────────────────────┘
//!   注意：SYN 和 FIN 各占一个序列号，但不携带实际数据
class TCPReceiver {
    //! 流重组器：负责将乱序数据按顺序拼好
    StreamReassembler _reassembler;

    //! 容量上限
    size_t _capacity;

    //! 是否已经收到过 SYN（TCP 三次握手的第一步）
    //! 在收到 SYN 之前，接收器不处理任何数据
    bool _syn;

    //! 初始序列号（ISN）：SYN 报文段携带的序列号
    //! 这是整个序列号空间的起点，后续所有转换都以它为基准
    WrappingInt32 _isn;

  public:
    //! 构造函数：创建一个容量为 capacity 的 TCP 接收器
    TCPReceiver(const size_t capacity) : _reassembler(capacity), _capacity(capacity), _syn(false), _isn(0) {}

    // ===== 反馈给远端发送者的信息 =====

    //! 确认号（ackno）：告诉发送方"我期望收到的下一个字节的序列号"
    //! - 如果还没收到 SYN，返回空（nullopt）
    //! - = first_unassembled 的流索引 + 1（SYN 占一个序列号）
    //! - 如果流已经结束（收到并处理了 FIN），再 +1（FIN 也占一个序列号）
    //! - 最后用 wrap() 转换回 32 位回绕序列号
    std::optional<WrappingInt32> ackno() const;

    //! 窗口大小（window_size）：告诉发送方"我还能接收多少字节"
    //! = first_unacceptable - first_unassembled
    //! 即：从"下一个期望重组的位置"到"不可接受位置"之间的距离
    size_t window_size() const;

    //! 暂存区中还有多少字节未重组
    size_t unassembled_bytes() const { return _reassembler.unassembled_bytes(); }

    //! 核心接口：收到一个 TCP 报文段后的处理
    //! 从 TCP 报文段中提取数据，转换序列号，交给重组器处理
    void segment_received(const TCPSegment &seg);

    //! 获取输出字节流的引用（供上层应用读取已重组的数据）
    ByteStream &stream_out() { return _reassembler.stream_out(); }
    const ByteStream &stream_out() const { return _reassembler.stream_out(); }
};

#endif  // SPONGE_LIBSPONGE_TCP_RECEIVER_HH
