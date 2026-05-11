#include "eventloop.hh"

#include "util.hh"

#include <cerrno>
#include <stdexcept>
#include <system_error>
#include <utility>
#include <vector>

using namespace std;

// ============================================================================
// service_count()：读/写计数，用于检测回调是否真正消费了 fd
//
// FileDescriptor 内部维护 read_count / write_count，每次真正读写时递增。
// 在执行 callback() 前后分别采样此计数，若前后相等说明 callback 没有读写 fd，
// 触发"忙等检测"（见下方）。
// ============================================================================
unsigned int EventLoop::Rule::service_count() const {
    return direction == Direction::In ? fd.read_count() : fd.write_count();
}

// ============================================================================
// add_rule()：注册一条 I/O 规则
//
// 注意：fd.duplicate() 会对 fd 调用 dup(2)，让规则持有独立的文件描述符副本。
// 这样即使调用方的 fd 变量被销毁，EventLoop 里的规则仍然有效。
// 同一个底层 fd 可以有多条规则（例如同时监听可读和可写），dup 出来的副本
// 共享同一个内核文件描述，其中任意一个就绪，poll 都会返回。
// ============================================================================
void EventLoop::add_rule(const FileDescriptor &fd,
                         const Direction direction,
                         const CallbackT &callback,
                         const InterestT &interest,
                         const CallbackT &cancel) {
    _rules.push_back({fd.duplicate(), direction, callback, interest, cancel});
}

// ============================================================================
// wait_next_event()：EventLoop 的核心——一次 poll 迭代
//
// 整体流程分三个阶段：
//   阶段一（构造 pollfd 数组）：遍历 _rules，
//     - 已 EOF 或 closed 的 fd → 取消规则，erase
//     - interest() = true → 加入 pollfd 数组，设置监听事件
//     - interest() = false → 加入 pollfd 数组，但 events=0（只监听错误）
//   阶段二（调用 poll）：
//     - poll(2) 阻塞，直到有 fd 就绪或超时
//   阶段三（处理结果）：遍历就绪的 fd，
//     - POLLERR/POLLNVAL → 抛异常
//     - POLLHUP 且没有数据可读 → 取消规则（fd 已挂起，永远不会再有数据）
//     - 就绪且关心的事件 → 调用 callback()，检测忙等
// ============================================================================
EventLoop::Result EventLoop::wait_next_event(const int timeout_ms) {
    // ── 阶段一：遍历所有规则，构造 pollfd 数组 ────────────────────────────
    vector<pollfd> pollfds{};
    pollfds.reserve(_rules.size());
    bool something_to_poll = false;  // 是否有至少一条规则真正需要 poll

    // 注意：循环体内可能 erase 元素，所以用手动迭代而非范围 for
    for (auto it = _rules.cbegin(); it != _rules.cend();) {
        const auto &this_rule = *it;

        // 【提前清理 1】读方向的 fd 已经到达 EOF → 不会再有数据，直接取消
        // eof() 在 FileDescriptor 里由 read() 返回 0 字节时置位
        if (this_rule.direction == Direction::In && this_rule.fd.eof()) {
            this_rule.cancel();
            it = _rules.erase(it);  // erase 返回下一个有效迭代器
            continue;
        }

        // 【提前清理 2】fd 已关闭 → 取消规则
        if (this_rule.fd.closed()) {
            this_rule.cancel();
            it = _rules.erase(it);
            continue;
        }

        if (this_rule.interest()) {
            // 本轮需要监控这个 fd：填入真实事件掩码（POLLIN 或 POLLOUT）
            // revents 初始化为 0，poll(2) 返回后由内核填写实际发生的事件
            pollfds.push_back({this_rule.fd.fd_num(), static_cast<short>(this_rule.direction), 0});
            something_to_poll = true;
        } else {
            // 本轮不关心这个 fd（interest() = false），但仍然占一个 pollfd 槽位。
            // events = 0 意味着不监听任何可读/可写事件，但 poll(2) 仍然会
            // 把 POLLERR/POLLNVAL 写入 revents，让我们有机会检测到 fd 出错。
            // 这样做的目的：pollfds 的下标与 _rules 的下标一一对应，
            // 阶段三遍历时可以用同一个 idx 同时访问规则和 pollfd 结果。
            pollfds.push_back({this_rule.fd.fd_num(), 0, 0});
        }
        ++it;
    }

    // 所有规则都不需要 poll（全部 interest() = false 或全被 erase）→ 通知退出
    // TCP 连接关闭后，EventLoop 的四条规则都会失效，这里返回 Exit，
    // _tcp_loop() 收到 Exit 后退出后台线程。
    if (not something_to_poll) {
        return Result::Exit;
    }

    // ── 阶段二：调用 poll(2) ──────────────────────────────────────────────
    //
    // poll(2) 语义：
    //   - 监控 pollfds 中每个 fd 是否有 events 指定的事件发生
    //   - 阻塞至多 timeout_ms 毫秒（TCP 循环里传 TCP_TICK_MS = 10ms）
    //   - 返回值：就绪的 fd 数量；0 = 超时；-1 = 出错（SystemCall 会抛异常）
    //
    // 为什么 10ms 超时？
    //   TCP 需要定期调用 TCPConnection::tick() 驱动重传定时器。
    //   如果永久阻塞在 poll 里，定时器就永远无法推进。
    //   10ms 超时保证每隔约 10ms 就有机会执行 tick()。
    try {
        if (0 == SystemCall("poll", ::poll(pollfds.data(), pollfds.size(), timeout_ms))) {
            return Result::Timeout;  // 超时：没有 fd 就绪，调用方会推进时钟
        }
    } catch (unix_error const &e) {
        // EINTR：poll 被信号中断（如 Ctrl-C），优雅退出而非抛异常
        if (e.code().value() == EINTR) {
            return Result::Exit;
        }
        // 其他错误继续向上抛（如 EBADF、EFAULT 等系统错误）
        throw;
    }

    // ── 阶段三：处理 poll 结果 ────────────────────────────────────────────
    //
    // 使用结构化绑定同时推进两个游标：
    //   it  → _rules 链表迭代器
    //   idx → pollfds 数组下标
    // 两者一一对应（阶段一构造时保证了这一点）。
    for (auto [it, idx] = make_pair(_rules.begin(), size_t(0)); it != _rules.end(); ++idx) {
        const auto &this_pollfd = pollfds[idx];

        // 【错误检测】POLLERR = fd 出错；POLLNVAL = fd 不是合法的打开文件
        // 这两种情况通常意味着代码 bug（如双重关闭），直接抛异常暴露问题
        const auto poll_error = static_cast<bool>(this_pollfd.revents & (POLLERR | POLLNVAL));
        if (poll_error) {
            throw runtime_error("EventLoop: error on polled file descriptor");
        }

        const auto &this_rule = *it;

        // poll_ready：fd 上发生了我们关心的事件（可读 or 可写）
        const auto poll_ready = static_cast<bool>(this_pollfd.revents & this_pollfd.events);

        // poll_hup：对端已经挂断（hangup）
        // 对于 socket：对端调用了 shutdown(SHUT_WR) 或 close()
        // 对于管道：写端已关闭
        const auto poll_hup = static_cast<bool>(this_pollfd.revents & POLLHUP);

        // 【POLLHUP 且没有数据】：fd 已经永久失效
        //
        // 条件解析：
        //   poll_hup       → 对端已挂断
        //   this_pollfd.events != 0  → 我们确实在关心这个 fd（interest() = true）
        //   !poll_ready    → 没有我们关心的事件同时发生
        //
        // 为什么需要 !poll_ready？
        //   POLLHUP 和 POLLIN 可以同时出现：例如对端发完最后一批数据后关闭，
        //   此时 revents = POLLIN | POLLHUP，我们应该先读完这批数据（poll_ready = true），
        //   而不是直接取消规则。
        //   只有当 POLLHUP 单独出现、没有数据可读时，才说明 fd 真的废了。
        if (poll_hup && this_pollfd.events && !poll_ready) {
            this_rule.cancel();
            it = _rules.erase(it);
            continue;
        }

        if (poll_ready) {
            // 【忙等检测】：
            // poll(2) 是水平触发（level-triggered）：只要 fd 处于就绪状态，
            // 每次 poll 都会立刻返回。
            //
            // 如果 callback() 没有真正读写 fd（service_count 不变），
            // 而 interest() 仍然返回 true（还想继续监控），
            // 那么下一轮 poll 会立刻再次返回，形成 CPU 100% 的忙等循环。
            // 这里提前检测这种 bug 并抛出异常。
            //
            // 合法的退出方式之一：callback() 处理完后让 interest() 返回 false，
            // 这样即使没有读写 fd，也不会进入忙等（例如发送队列已空时停止监控可写）。
            const auto count_before = this_rule.service_count();
            this_rule.callback();

            if (count_before == this_rule.service_count() and this_rule.interest()) {
                throw runtime_error(
                    "EventLoop: busy wait detected: callback did not read/write fd and is still interested");
            }
        }

        ++it;  // 只有没有调用 erase() 时才手动推进迭代器（erase 已返回下一个）
    }

    return Result::Success;
}
