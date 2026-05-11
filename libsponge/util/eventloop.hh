#ifndef SPONGE_LIBSPONGE_EVENTLOOP_HH
#define SPONGE_LIBSPONGE_EVENTLOOP_HH

#include "file_descriptor.hh"

#include <cstdlib>
#include <functional>
#include <list>
#include <poll.h>

// ============================================================================
// EventLoop —— 整个协议栈异步 I/O 的调度核心
//
// 【工作原理】
//   EventLoop 本质是对 poll(2) 系统调用的封装：
//
//   1. 通过 add_rule() 注册"规则"（Rule），每条规则绑定：
//      - 一个 fd（文件描述符）
//      - 关心的方向（可读 In 或可写 Out）
//      - interest()：是否需要 poll 这个 fd（返回 false 则跳过）
//      - callback()：fd 就绪时执行的动作
//      - cancel()：fd 不再需要时的清理回调
//
//   2. wait_next_event(timeout_ms) 每次被调用时：
//      a. 收集所有 interest() 返回 true 的规则，构造 pollfd 数组
//      b. 调用 poll(2) 等待，最多等 timeout_ms 毫秒
//      c. 对每个就绪的 fd，执行其 callback()
//      d. 删除 fd 已关闭（EOF/挂起）的规则
//      e. 如果所有规则都被删除，返回 Result::Exit，通知调用方退出循环
//
// 【与 TCP 协议栈的关系】
//   _initialize_TCP() 向 EventLoop 注册了四条规则，覆盖所有 I/O 路径：
//   Rule1: _datagram_adapter 可读  → segment_received()（收到对端数据包）
//   Rule2: _thread_data 可读       → tcp->write()（应用有新数据要发送）
//   Rule3: _thread_data 可写       → inbound_stream → 管道（有数据要交给应用）
//   Rule4: _datagram_adapter 可写  → 把 segments_out 队列里的包发出去
//
//   _tcp_loop() 不断调用 wait_next_event()，每 TCP_TICK_MS(10ms) 唤醒一次，
//   同时调用 TCPConnection::tick() 推进定时器（重传超时等）
// ============================================================================

//! Waits for events on file descriptors and executes corresponding callbacks.
class EventLoop {
  public:
    //! 关心的 I/O 方向，直接映射到 poll(2) 的事件标志
    enum class Direction : short {
        In = POLLIN,   //!< fd 可读时触发（有数据到来）
        Out = POLLOUT  //!< fd 可写时触发（发送缓冲区有空间）
    };

  private:
    using CallbackT = std::function<void(void)>;  //!< fd 就绪时执行的回调
    using InterestT = std::function<bool(void)>;  //!< 返回 true 表示此刻需要 poll 这个 fd

    //! 一条 I/O 规则：描述"在什么条件下 poll 哪个 fd，就绪时做什么"
    class Rule {
      public:
        FileDescriptor fd;    //!< 被监控的文件描述符
        Direction direction;  //!< 关心读（In）还是写（Out）
        CallbackT callback;   //!< fd 就绪时的处理逻辑
        InterestT interest;   //!< 是否需要 poll（返回 false 则本轮跳过）
        CallbackT cancel;     //!< 规则被取消时的清理逻辑（如 fd 挂起/EOF）

        //! 返回该 fd 被读/写的总次数（用于检测规则是否有活动）
        unsigned int service_count() const;
    };

    std::list<Rule> _rules{};  //!< 已注册且未取消的规则列表

  public:
    //! wait_next_event 的返回值
    enum class Result {
        Success,  //!< 至少一条规则被触发，完成了 I/O
        Timeout,  //!< 超时内无规则触发（正常情况，继续循环）
        Exit      //!< 所有规则都已取消（连接关闭），通知调用方退出
    };

    //! 注册一条 I/O 规则
    //! \param fd         要监控的文件描述符
    //! \param direction  监控读（In）还是写（Out）
    //! \param callback   fd 就绪时调用
    //! \param interest   每轮 poll 前询问"现在需要监控吗"，默认始终监控
    //! \param cancel     规则被取消时调用（可选清理逻辑）
    void add_rule(const FileDescriptor &fd,
                  const Direction direction,
                  const CallbackT &callback,
                  const InterestT &interest = [] { return true; },
                  const CallbackT &cancel = [] {});

    //! 调用 poll(2) 等待事件，触发就绪的回调，返回本轮结果
    //! \param timeout_ms  等待超时毫秒数（TCP_TICK_MS = 10ms）
    Result wait_next_event(const int timeout_ms);
};

using Direction = EventLoop::Direction;

#endif  // SPONGE_LIBSPONGE_EVENTLOOP_HH
