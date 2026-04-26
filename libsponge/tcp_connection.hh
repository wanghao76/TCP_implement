#ifndef SPONGE_LIBSPONGE_TCP_FACTORED_HH
#define SPONGE_LIBSPONGE_TCP_FACTORED_HH

#include "tcp_config.hh"
#include "tcp_receiver.hh"
#include "tcp_sender.hh"
#include "tcp_state.hh"

//! \brief TCP 连接（TCPConnection）—— 完整的 TCP 端点
//!
//! 这是整个 TCP 协议栈的"总指挥"，将之前实现的所有模块组装在一起：
//!
//!   应用层 ←→ ByteStream ←→ StreamReassembler ←→ TCPReceiver ─┐
//!                                                               ├─ TCPConnection ←→ 网络
//!   应用层 ←→ ByteStream ←→                     TCPSender   ───┘
//!
//! TCPConnection 负责：
//!   1. 协调 TCPSender 和 TCPReceiver 的协作
//!   2. 从 Sender 取出报文段，附加 Receiver 的 ackno/window_size，发到网络
//!   3. 从网络收到报文段，分发给 Receiver 和 Sender 处理
//!   4. 管理连接的生命周期：建立（SYN）、数据传输、关闭（FIN）、异常终止（RST）
//!   5. 处理 TIME_WAIT 状态（lingering）：关闭后等待一段时间确保对方收到最后的 ACK
class TCPConnection {
  private:
    //! TCP 配置参数（容量、超时时间、固定ISN等）
    TCPConfig _cfg;

    //! TCP 接收器：处理收到的报文段，重组数据
    TCPReceiver _receiver{_cfg.recv_capacity};

    //! TCP 发送器：从字节流读取数据，构造并发送报文段
    TCPSender _sender{_cfg.send_capacity, _cfg.rt_timeout, _cfg.fixed_isn};

    //! 发送队列：TCPConnection 组装好的报文段（已附加 ACK 信息），等待发到网络上
    //! 注意区分：_sender.segments_out() 是 Sender 的原始输出，
    //!          _segments_out 是 Connection 加工后的最终输出
    std::queue<TCPSegment> _segments_out{};

    //! 是否在两端流都结束后继续保持活跃（lingering）
    //! 默认 true：关闭后等待 10 * rt_timeout 毫秒（TIME_WAIT 状态）
    //!           防止对方没收到我们最后的 ACK 而重传 FIN
    //! 设为 false：当对方先关闭流时（被动关闭方），不需要 linger
    bool _linger_after_streams_finish{true};

    //! 连接是否仍然活跃
    //! true = 连接正在运行（包括 TIME_WAIT 等待期）
    //! false = 连接已彻底关闭（正常关闭或异常终止）
    bool _isactive{true};

    //! 距离上次收到报文段过了多少毫秒（用于判断 TIME_WAIT 是否到期）
    size_t _time_since_last_segment_received{0};

  public:
    // ===== 写入端接口（供应用层使用） =====

    //! 主动发起连接：发送 SYN 报文段（TCP 三次握手第一步）
    void connect();

    //! 向发送字节流写入数据，并尝试构造报文段发送
    //! \returns 实际写入的字节数
    size_t write(const std::string &data);

    //! 发送字节流的剩余容量（还能写入多少字节）
    size_t remaining_outbound_capacity() const;

    //! 关闭发送端（告诉对方"我不再发数据了"，会触发发送 FIN）
    void end_input_stream();

    // ===== 读取端接口（供应用层使用） =====

    //! 获取接收字节流（应用层从这里读取对方发来的数据）
    ByteStream &inbound_stream() { return _receiver.stream_out(); }

    // ===== 状态查询（主要用于测试） =====

    //! 在途字节数
    size_t bytes_in_flight() const;

    //! 未重组字节数
    size_t unassembled_bytes() const;

    //! 距离上次收到报文段经过的毫秒数
    size_t time_since_last_segment_received() const;

    //! 获取当前 TCP 状态（由 Sender/Receiver 状态组合而成）
    TCPState state() const { return {_sender, _receiver, active(), _linger_after_streams_finish}; };

    // ===== 操作系统/网络层调用的接口 =====

    //! 收到一个来自网络的报文段
    void segment_received(const TCPSegment &seg);

    //! 时钟滴答：通知连接时间过了 ms_since_last_tick 毫秒
    void tick(const size_t ms_since_last_tick);

    //! 获取最终发送队列（操作系统从这里取报文段，封装成 IP 数据报发到网络）
    std::queue<TCPSegment> &segments_out() { return _segments_out; }

    //! 连接是否仍然活跃（任意一端还在运行，或处于 TIME_WAIT 等待期）
    bool active() const;

    //! 构造函数：从配置创建连接
    explicit TCPConnection(const TCPConfig &cfg) : _cfg{cfg} {}

    // ===== 构造/析构规则 =====
    // 允许移动，禁止拷贝，不允许默认构造

    ~TCPConnection();  //!< 析构函数：如果连接还活着，发送 RST 并异常关闭
    TCPConnection() = delete;
    TCPConnection(TCPConnection &&other) = default;
    TCPConnection &operator=(TCPConnection &&other) = default;
    TCPConnection(const TCPConnection &other) = delete;
    TCPConnection &operator=(const TCPConnection &other) = delete;

    // ===== 内部辅助函数 =====

    //! 从 Sender 取出报文段，附加 Receiver 的 ACK 信息，放入最终发送队列
    void send_segment();

    //! 构造并发送一个带 RST 标志的报文段（用于异常终止连接）
    void send_rst_segment();

    //! 检查是否满足正常关闭条件（双方都完成了数据传输）
    void clean_shutdown();

    //! 异常关闭：标记两端流为 error，连接变为不活跃
    void unclean_shutdown();
};

#endif  // SPONGE_LIBSPONGE_TCP_FACTORED_HH
