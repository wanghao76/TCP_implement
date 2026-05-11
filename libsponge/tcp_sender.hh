#ifndef SPONGE_LIBSPONGE_TCP_SENDER_HH
#define SPONGE_LIBSPONGE_TCP_SENDER_HH

#include "byte_stream.hh"
#include "tcp_config.hh"
#include "tcp_segment.hh"
#include "wrapping_integers.hh"

#include <functional>
#include <queue>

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

// ===== 重传定时器（RetransmissionTimer） =====
//
// TCP 的可靠传输依赖"超时重传"机制：
//   发送一个报文段后启动定时器，如果超时还没收到确认（ACK），就重新发送。
//
// 这个类封装了定时器的三个核心操作：
//   start(rto)：启动/重启定时器，设置超时时长为 rto 毫秒
//   stop()：停止定时器（所有报文段都已被确认时）
//   tick(ms)：时间流逝 ms 毫秒，检查是否超时
class RetransmissionTimer {
  public:
    //! 启动或重启定时器，设置剩余时间为 rto 毫秒
    void start(const unsigned int rto) {
        _is_started = true;
        _is_expired = false;
        _remaining_time = rto;
    }

    //! 停止定时器（一切正常，没有需要等待确认的报文段了）
    void stop() {
        _is_started = false;
        _is_expired = false;
        _remaining_time = 0;
    }

    //! 时间流逝：每隔一段时间被调用，传入经过的毫秒数
    //! 如果剩余时间耗尽，标记为已超时（expired）
    void tick(const size_t ms_since_last_tick) {
        if (!is_start()) {
            return;
        }
        if (ms_since_last_tick >= _remaining_time) {
            _is_expired = true;
        } else {
            _remaining_time -= ms_since_last_tick;
        }
    }

    //! 定时器是否已超时（已启动 且 时间耗尽）
    bool is_expired() { return _is_expired && _is_started; }

    //! 定时器是否正在运行
    bool is_start() { return _is_started; }

  private:
    unsigned int _remaining_time{0};   // 距离超时还剩多少毫秒
    bool _is_expired{false};           // 是否已超时
    bool _is_started{false};           // 是否已启动
};

//! \brief TCP 发送器（TCPSender）
//!
//! 发送器的核心职责：
//!   1. 从 ByteStream 中读取数据，切分成 TCP 报文段（segment），发送出去
//!   2. 跟踪哪些报文段已发送但还没被确认（"在途"报文段）
//!   3. 管理重传定时器：超时未确认就重传最早的在途报文段
//!   4. 根据接收方通告的窗口大小（window_size）控制发送速率
//!
//! 发送器的状态机（隐式实现）：
//!   CLOSED:     next_seqno_absolute() == 0                    （还没发送 SYN）
//!   SYN_SENT:   next_seqno_absolute() > 0 && bytes_in_flight() == next_seqno_absolute()
//!               （SYN 已发送但还没被确认）
//!   SYN_ACKED:  正常数据传输阶段（SYN 已确认，还没发 FIN）
//!   FIN_SENT:   FIN 已发送但还没被确认
//!   FIN_ACKED:  FIN 已被确认，发送完毕
class TCPSender {
  private:
    // ===== 核心状态变量 =====

    //! 初始序列号（ISN）：SYN 报文段使用的序列号，随机生成或指定
    WrappingInt32 _isn;

    //! 发送队列：已构造好、等待 TCPConnection 取走并发送到网络上的报文段
    std::queue<TCPSegment> _segments_out{};

    //! 初始重传超时时间（RTO），由构造函数传入，作为基准值
    unsigned int _initial_retransmission_timeout;

    //! 输入字节流：上层应用写入数据到这里，发送器从这里读取数据构造报文段
    ByteStream _stream;

    //! 下一个要发送的字节的绝对序列号
    //! （注意是"序列号空间"，SYN 和 FIN 各占一个）
    uint64_t _next_seqno{0};

  private:
    // ===== 重传相关变量 =====

    //! 当前的重传超时时间（可能因指数退避而加倍）
    unsigned int _RTO{_initial_retransmission_timeout};

    //! 连续重传次数（用于判断连接是否已失效）
    unsigned int _retransmission_count{0};

    // ===== 窗口和确认跟踪 =====

    //! 上一次收到的确认号（绝对序列号），表示接收方已确认到这个位置
    uint64_t _last_ackno{0};

    //! 上一次收到的窗口大小
    //! 初始为 1（在收到第一个 ACK 之前，假设窗口为 1，用于发送 SYN）
    uint16_t _last_win{1};

    //! 重传定时器
    RetransmissionTimer _timer{};

    //! 在途报文段队列（已发送但还没被确认的报文段）
    //! 按发送顺序排列，超时时重传队首（最早发送的）
    std::queue<TCPSegment> _outstanding_seg{};

    //! 内部辅助函数：发送一个报文段
    //! 设置序列号 → 更新 _next_seqno → 放入发送队列和在途队列 → 启动定时器
    void send_segment(TCPSegment &seg);

  public:
    //! 构造函数
    //! \param capacity    输入字节流的容量
    //! \param retx_timeout 初始重传超时时间（毫秒）
    //! \param fixed_isn    固定的 ISN（用于测试），如果不指定则随机生成
    TCPSender(const size_t capacity = TCPConfig::DEFAULT_CAPACITY,
              const uint16_t retx_timeout = TCPConfig::TIMEOUT_DFLT,
              const std::optional<WrappingInt32> fixed_isn = {});

    //! 获取输入字节流的引用（上层应用往里写数据）
    ByteStream &stream_in() { return _stream; }
    const ByteStream &stream_in() const { return _stream; }

    // ===== 三个核心驱动函数 =====

    //! 收到接收方的确认：更新 ackno 和窗口大小，清除已确认的在途报文段，
    //! 重置重传计数器和 RTO，然后尝试填满窗口
    void ack_received(const WrappingInt32 ackno, const uint16_t window_size);

    //! 发送一个空报文段（不携带任何数据，不占序列号空间）
    //! 用于发送纯 ACK 或 keep-alive 探测
    void send_empty_segment();

    //! 核心发送逻辑：尽可能多地发送报文段，填满接收方的窗口
    //! 从 ByteStream 读取数据，切分成不超过 MAX_PAYLOAD_SIZE 的段
    void fill_window();

    //! 时钟滴答：通知发送器时间过了 ms_since_last_tick 毫秒
    //! 如果定时器超时，重传最早的在途报文段，并执行指数退避
    void tick(const size_t ms_since_last_tick);

    // ===== 状态查询 =====

    //! 在途字节数：已发送但还没被确认的字节数（序列号空间）
    size_t bytes_in_flight() const;

    //! 连续重传次数
    unsigned int consecutive_retransmissions() const;

    //! 获取发送队列（TCPConnection 从这里取报文段发到网络上）
    std::queue<TCPSegment> &segments_out() { return _segments_out; }

    //! 下一个要发送的绝对序列号
    uint64_t next_seqno_absolute() const { return _next_seqno; }

    //! 下一个要发送的 32 位回绕序列号
    WrappingInt32 next_seqno() const { return wrap(_next_seqno, _isn); }
};

#endif  // SPONGE_LIBSPONGE_TCP_SENDER_HH