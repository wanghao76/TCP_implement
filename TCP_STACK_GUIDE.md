# TCP 协议栈完整实现 —— 架构文档与五模块协作详解

## 目录

1. [项目总览](#1-项目总览)
2. [整体架构图](#2-整体架构图)
3. [五个核心模块详解](#3-五个核心模块详解)
4. [经典通信示例：从用户发送 "Hello" 到对方收到](#4-经典通信示例从用户发送-hello-到对方收到)
5. [TCP 生命周期：三次握手 → 数据传输 → 四次挥手](#5-tcp-生命周期三次握手--数据传输--四次挥手)
6. [辅助模块与基础设施](#6-辅助模块与基础设施)
7. [如何运行](#7-如何运行)
8. [关键设计决策](#8-关键设计决策)

---

## 1. 项目总览

这个项目实现了一个**完整的用户空间 TCP 协议栈**。它不依赖操作系统内核的 TCP 实现，
而是从零开始，用 C++ 在用户空间实现了 TCP 协议的所有核心功能：

- **可靠传输**：通过序列号、确认号、超时重传保证数据不丢失
- **有序传输**：通过流重组器保证乱序到达的数据最终有序交付
- **流量控制**：通过滑动窗口机制防止发送方淹没接收方
- **连接管理**：完整的三次握手建连和四次挥手关闭

### 1.1 这个 TCP 栈走的不是系统的 TCP

项目中有两种运行方式都绕过了内核 TCP：

| 方式 | 传输介质 | 是否需要 sudo |
|------|----------|--------------|
| TCP over UDP | UDP Socket 作为"哑管道" | 不需要 |
| TCP over IP/TUN | TUN 虚拟网卡直接读写 IP 包 | 需要 |

在这两种方式中，**所有 TCP 逻辑（握手、重传、流控、关闭）都由我们的五个模块处理**，
UDP/TUN 只负责搬运原始字节。

---

## 2. 整体架构图

```
┌─────────────────────────────────────────────────────────────────────┐
│                        应用层 (Application)                          │
│                   tcp_demo / tcp_echo_server / tcp_echo_client       │
│                                                                      │
│   应用层通过 write()/read() 与 TCP 协议栈交互                         │
│   就像使用普通的 socket 一样                                          │
└──────────────────────────┬──────────────────────────────────────────┘
                           │
                           ▼
┌──────────────────────────────────────────────────────────────────────┐
│                   TCPSpongeSocket（适配层）                           │
│                                                                      │
│   把 TCPConnection 封装成类似 Unix Socket 的接口                     │
│   开两个线程：                                                       │
│     主线程：应用层 read()/write()                                    │
│     TCP线程：事件循环（收发报文段、tick 驱动时钟）                    │
│   两个线程通过 Unix domain socket pair 通信                          │
└──────────────────────────┬──────────────────────────────────────────┘
                           │
                           ▼
┌──────────────────────────────────────────────────────────────────────┐
│               ⭐ TCPConnection（五号模块 —— 总调度员）               │
│                                                                      │
│   职责：协调 TCPSender 和 TCPReceiver 的协作                        │
│                                                                      │
│   ┌─────────────────────────────────────────────────────────┐       │
│   │                    发送方向（Outbound）                   │       │
│   │                                                          │       │
│   │  应用层 write()                                          │       │
│   │    → ByteStream(outbound)   [有序字节流缓冲区]           │       │
│   │    → TCPSender              [从流中取数据,构造报文段]     │       │
│   │      └→ fill_window()       [填充发送窗口]               │       │
│   │      └→ RetransmissionTimer [管理超时重传]                │       │
│   │    → send_segment()         [附加 ACK 信息]              │       │
│   │    → segments_out()         [最终发送队列]                │       │
│   └─────────────────────────────────────────────────────────┘       │
│                                                                      │
│   ┌─────────────────────────────────────────────────────────┐       │
│   │                    接收方向（Inbound）                    │       │
│   │                                                          │       │
│   │  segment_received()         [收到对方报文段]              │       │
│   │    → TCPReceiver            [解析报文段,转换序列号]       │       │
│   │      └→ StreamReassembler   [重组乱序数据]               │       │
│   │        └→ ByteStream(inbound) [有序字节流缓冲区]         │       │
│   │    → 应用层 read()                                       │       │
│   └─────────────────────────────────────────────────────────┘       │
│                                                                      │
│   连接生命周期管理：                                                 │
│     clean_shutdown()   → 正常关闭（四次挥手 + TIME_WAIT）           │
│     unclean_shutdown() → 异常关闭（RST）                            │
└──────────────────────────┬──────────────────────────────────────────┘
                           │
                           ▼
┌──────────────────────────────────────────────────────────────────────┐
│                   FdAdapter（网络适配层）                             │
│                                                                      │
│   TCPOverUDPSocketAdapter  → 把 TCPSegment 封装在 UDP 中收发        │
│   TCPOverIPv4OverTunFdAdapter → 把 TCPSegment 封装在 IP 中,通过 TUN │
└──────────────────────────┬──────────────────────────────────────────┘
                           │
                           ▼
┌──────────────────────────────────────────────────────────────────────┐
│                       物理网络 (Network)                             │
│                   UDP 数据报 / IP 数据包 / 以太网帧                  │
└──────────────────────────────────────────────────────────────────────┘
```

---

## 3. 五个核心模块详解

### 3.1 ByteStream —— 有序字节流（一号模块）

**文件**: `libsponge/byte_stream.hh`, `byte_stream.cc`

**角色**: TCP 协议栈中最基础的构建块，是一个固定容量的 FIFO 字节流。

**在协议栈中出现了两次**：
- **发送方向的 ByteStream**（outbound）：应用层写入数据 → TCPSender 读出构造报文段
- **接收方向的 ByteStream**（inbound）：StreamReassembler 写入重组后的数据 → 应用层读出

```
应用层写入 "Hello"
    │
    ▼
┌──────────────────────────────┐
│  ByteStream (deque<char>)    │
│  容量: 65535 字节             │
│                              │
│  write("Hello") → 写入队尾   │
│  read(5) → 从队头读出        │
│  peek_output(5) → 只看不取   │
│  pop_output(5) → 丢弃已读    │
│                              │
│  eof() → 写端关闭且读完      │
│  input_ended() → 写端已关闭  │
└──────────────────────────────┘
    │
    ▼
TCPSender 读出构造报文段
```

**关键属性**:
- `remaining_capacity()`: 还能写入多少 —— 用于流量控制
- `buffer_size()`: 当前缓存了多少 —— 用于判断是否有数据可发

### 3.2 StreamReassembler —— 乱序重组器（二号模块）

**文件**: `libsponge/stream_reassembler.hh`, `stream_reassembler.cc`

**角色**: 网络中数据包可能乱序、重复到达，StreamReassembler 负责把它们按正确顺序重组后写入 ByteStream。

```
假设对方发了 3 个报文段，但到达顺序是 2, 3, 1：

  到达 #2: push_substring("World", index=5, eof=false)
    → _buf: [{idx=5, data="World"}]           未写入 ByteStream（前面还有空洞）
    
  到达 #3: push_substring("!", index=10, eof=true)
    → _buf: [{idx=5, data="World"}, {idx=10, data="!"}]  仍有空洞
    
  到达 #1: push_substring("Hello", index=0, eof=false)
    → "Hello" 直接写入 ByteStream（连续了！）
    → 检查 _buf，"World" 也连续了 → 写入
    → 检查 _buf，"!" 也连续了 → 写入
    → ByteStream 中现在有 "HelloWorld!"，并标记 eof
```

**三个关键位置**:
```
  已读取     已重组但未读     暂存区（乱序）     不可接受
|---------|--------------|-----|-----|------|-----------→
0    first_unread   first_unassembled              first_unacceptable
         ↑                ↑                              ↑
      应用层已读     等待连续写入                   超出容量范围
```

### 3.3 TCPReceiver —— TCP 接收器（三号模块）

**文件**: `libsponge/tcp_receiver.hh`, `tcp_receiver.cc`

**角色**: 把收到的 TCP 报文段"翻译"给 StreamReassembler。核心工作是**序列号转换**。

**为什么需要序列号转换？**

TCP 报文段中的 `seqno` 是 32 位环绕整数（0 ~ 2^32-1），而 StreamReassembler 需要 64 位的 `stream_index`。TCPReceiver 负责这个翻译：

```
TCP 报文段:  seqno = 2137893543 (32位, 从随机ISN开始)
                 │
                 ▼ unwrap()
absolute seqno = 1 (64位, SYN占位置0)
                 │
                 ▼ -1 (减去SYN)
stream_index   = 0 (StreamReassembler 的下标)
```

**TCPReceiver 的三个关键输出**:
- `ackno()`: 告诉对方"我期望收到的下一个 seqno"
- `window_size()`: 告诉对方"我还能接受多少字节" → **流量控制的核心**
- `stream_out()`: 提供给应用层读取的 ByteStream

**状态机**:
```
  ──→ [LISTEN] ──收到SYN──→ [SYN_RECV] ──收到FIN──→ [FIN_RECV]
        等待连接              数据传输中              对方已关闭
```

### 3.4 TCPSender —— TCP 发送器（四号模块）

**文件**: `libsponge/tcp_sender.hh`, `tcp_sender.cc`

**角色**: 从 ByteStream 读取数据，构造 TCP 报文段，管理发送窗口和超时重传。

**三个驱动函数**:

```
fill_window()                        ack_received(ackno, win)
  ↓                                    ↓
  从 ByteStream 读数据                 释放已确认的在途报文段
  构造报文段（≤ MAX_PAYLOAD_SIZE）      更新发送窗口大小
  放入 segments_out() 和               重置重传计时器
  _outstanding_seg（在途队列）           尝试 fill_window() 发更多
                                     
                 tick(ms_since_last_tick)
                   ↓
                   检查重传定时器是否超时
                   超时 → 重传最早的在途报文段
                   超时 → 指数退避（RTO *= 2）
```

**发送窗口机制**:
```
                    发送窗口 (由对方的 window_size 决定)
                  ┌──────────────────────────────┐
  已确认的数据    │  在途数据     │  可以发送      │  不能发送
  ─────────────┼──────────────┼───────────────┼────────────→
              ackno        next_seqno    ackno + window
```

**超时重传流程**:
```
  发送报文段 → 启动计时器(RTO ms)
       ↓
  RTO 到期还没收到 ACK？
       ↓
  重传最早的在途报文段
  RTO *= 2 (指数退避)
  重置计时器
       ↓
  连续重传超过 8 次？→ 通知 TCPConnection → 发 RST → 异常关闭
```

### 3.5 TCPConnection —— 总调度员（五号模块）

**文件**: `libsponge/tcp_connection.hh`, `tcp_connection.cc`

**角色**: 把上面四个模块组装成一个完整的 TCP 端点。它自己不实现传输逻辑，只做事件分发和输出组装。

**被动驱动模型** —— 五个外部事件推动整个协议栈运转：

```
  connect()           → Sender.fill_window() 发 SYN
  write(data)         → ByteStream.write() → Sender.fill_window() → send_segment()
  end_input_stream()  → ByteStream.end_input() → Sender.fill_window() 发 FIN
  segment_received()  → Receiver 处理 → Sender.ack_received() → send_segment()
  tick(ms)            → Sender.tick() 检查重传 → send_segment()
```

**send_segment() —— 捎带确认机制**:

这是 TCPConnection 最核心的函数。Sender 构造的报文段只有 seqno + payload，
Connection 在上面"盖章"——附加 Receiver 的 ackno 和 window_size：

```
Sender 输出:    [seqno=100, payload="Hello"]
                        │
                  send_segment()
                        │
                        ▼
Connection 输出: [seqno=100, payload="Hello", ACK, ackno=500, win=65535]
                                               ↑              ↑
                                        来自 Receiver    来自 Receiver
                                        "我收到了你的     "我还能收
                                         数据到500"       65535字节"
```

每个发出的报文段都**顺便**告诉对方接收方向的信息（捎带确认 piggybacking），
这是 TCP 全双工通信的核心设计。

---

## 4. 经典通信示例：从用户发送 "Hello" 到对方收到

以 `tcp_demo` 为例，追踪 "Hello, TCP!" 从客户端到服务器的完整路径：

### 4.1 客户端发送

```
步骤1: 应用层调用 client.write("Hello, TCP!")
  │
  ▼
步骤2: TCPConnection::write("Hello, TCP!")
  │
  ├→ _sender.stream_in().write("Hello, TCP!")
  │    → ByteStream._buff 中现在有 11 字节: ['H','e','l','l','o',',',' ','T','C','P','!']
  │
  ├→ _sender.fill_window()
  │    → 检查发送窗口: window_size=65535, bytes_in_flight=0
  │    → 可发送 = 65535 - 0 = 65535 字节
  │    → 从 ByteStream 读出 "Hello, TCP!" (11字节, ≤ MAX_PAYLOAD_SIZE=1452)
  │    → 构造 TCPSegment:
  │        seqno = ISN + 1 = 2137893543  (SYN 占了 ISN)
  │        payload = "Hello, TCP!"
  │    → 放入 _segments_out 队列
  │    → 同时放入 _outstanding_seg 队列（等待确认）
  │    → 启动重传计时器
  │
  └→ TCPConnection::send_segment()
       → 从 _sender.segments_out() 取出报文段
       → 附加 Receiver 的 ACK 信息:
           seg.header().ack = true
           seg.header().ackno = 2922036615  (期望收到的下一个序列号)
           seg.header().win = 65535
       → 放入 TCPConnection._segments_out
       → 最终报文段:
           [seqno=2137893543, ACK, ackno=2922036615, win=65535, payload="Hello, TCP!"]
```

### 4.2 网络传输

```
步骤3: TCPSpongeSocket 事件循环检测到 segments_out 非空
  │
  └→ FdAdapter::write(seg)
       → TCPOverUDPSocketAdapter: 把 TCPSegment 序列化，封装在 UDP 中发送
       → 或 TCPOverIPv4OverTunFdAdapter: 封装在 IPv4 中，写入 TUN 设备
  │
  ▼
  物理网络传输（UDP 数据报 / IP 数据包）
  │
  ▼
步骤4: 对方的 TCPSpongeSocket 事件循环检测到有新数据到达
  │
  └→ FdAdapter::read()
       → 从 UDP/TUN 读取原始字节
       → 解析出 TCPSegment
       → 返回给事件循环
```

### 4.3 服务器接收

```
步骤5: TCPConnection::segment_received(seg)
  │
  ├→ 重置 _time_since_last_segment_received = 0
  │
  ├→ 检查 RST → 没有
  │
  ├→ _receiver.segment_received(seg)
  │    │
  │    ├→ 提取 seqno = 2137893543
  │    │   ISN = 2137893542 (之前握手时记住的)
  │    │   unwrap(2137893543, 2137893542, checkpoint) → absolute_seqno = 1
  │    │   stream_index = 1 - 1 = 0  (减去 SYN 占的位置)
  │    │
  │    └→ _reassembler.push_substring("Hello, TCP!", 0, false)
  │         │
  │         ├→ _handle_substring("Hello, TCP!", 0)
  │         │    → 检查: index=0 == first_unassembled=0 → 数据是连续的！
  │         │    → 直接调用 _output.write("Hello, TCP!")
  │         │      → ByteStream._buff: ['H','e','l','l','o',',',' ','T','C','P','!']
  │         │
  │         └→ 检查 _buf（暂存区）是否有后续连续数据 → 没有
  │
  ├→ seg.header().ack == true
  │   → _sender.ack_received(ackno=2137893543, win=65535)
  │     → 检查在途报文段，释放已确认的
  │     → 更新窗口大小
  │
  ├→ seg.length_in_sequence_space() = 11 > 0
  │   但 _sender.segments_out() 可能为空
  │   → _sender.send_empty_segment()  (发一个空 ACK 表示"我收到了")
  │
  └→ send_segment()
       → 取出空 ACK 段，附加 Receiver 信息:
           ackno = 2137893554  (= 2137893543 + 11, "我收到了到这里")
           win = 65524          (= 65535 - 11, "我还能收这么多")

步骤6: 应用层调用 server.inbound_stream().read(11)
  │
  └→ ByteStream.read(11)
       → 从 _buff 队头取出 11 字节: "Hello, TCP!"
       → 返回给应用层
```

---

## 5. TCP 生命周期：三次握手 → 数据传输 → 四次挥手

### 5.1 三次握手（建立连接）

```
客户端                                             服务器
  │                                                  │
  │  1. client.connect()                             │
  │     → Sender.fill_window() 发 SYN               │
  │     → 进入 SYN_SENT                             │
  │                                                  │
  │ ─────── [SYN, seq=X] ──────────────────────────→ │
  │                                                  │  2. segment_received()
  │                                                  │     → Receiver: SYN_RECV
  │                                                  │     → 检测到被动打开
  │                                                  │     → connect() 发 SYN
  │                                                  │     → send_segment() 附 ACK
  │ ←─── [SYN+ACK, seq=Y, ack=X+1] ──────────────── │
  │                                                  │
  │  3. segment_received()                           │
  │     → Receiver: SYN_RECV                         │
  │     → Sender.ack_received(): SYN_ACKED           │
  │     → 进入 ESTABLISHED                          │
  │     → send_empty_segment(ACK)                    │
  │                                                  │
  │ ─────── [ACK, ack=Y+1] ────────────────────────→ │
  │                                                  │  → Sender.ack_received(): SYN_ACKED
  │           ESTABLISHED                            │  → ESTABLISHED
```

### 5.2 数据传输

```
客户端                                             服务器
  │                                                  │
  │  client.write("data")                            │
  │  → ByteStream.write()                            │
  │  → Sender.fill_window()                          │
  │  → send_segment() 附 ACK                        │
  │                                                  │
  │ ── [ACK, seq=X+1, ack=Y+1, payload="data"] ───→ │
  │                                                  │  → Receiver → Reassembler → ByteStream
  │                                                  │  → Sender.ack_received()
  │                                                  │  → send_empty_segment(ACK)
  │ ←─ [ACK, ack=X+5] ──────────────────────────── │
  │                                                  │
  │  Sender.ack_received()                           │
  │  → 释放在途数据                                  │
  │  → 可以发送更多                                  │
```

### 5.3 四次挥手（关闭连接）

```
客户端（主动关闭方）                                服务器（被动关闭方）
  │                                                  │
  │  client.end_input_stream()                       │
  │  → ByteStream.end_input()                        │
  │  → Sender.fill_window() 发 FIN                  │
  │  → FIN_WAIT_1                                    │
  │                                                  │
  │ ────── [FIN+ACK, seq=X] ──────────────────────→ │
  │                                                  │  → Receiver: FIN_RECV
  │                                                  │  → clean_shutdown():
  │                                                  │    input_ended && !eof
  │                                                  │    → linger = false
  │                                                  │  → CLOSE_WAIT
  │ ←────── [ACK, ack=X+1] ─────────────────────── │
  │                                                  │
  │  FIN_WAIT_2                                      │
  │                                                  │  server.end_input_stream()
  │                                                  │  → Sender.fill_window() 发 FIN
  │                                                  │  → LAST_ACK
  │ ←───── [FIN+ACK, seq=Y] ────────────────────── │
  │                                                  │
  │  → Receiver: FIN_RECV                            │
  │  → TIME_WAIT                                     │
  │                                                  │
  │ ────── [ACK, ack=Y+1] ────────────────────────→ │
  │                                                  │  → FIN_ACKED
  │                                                  │  → clean_shutdown():
  │                                                  │    linger=false → 立即关闭
  │                                                  │  → CLOSED ✓
  │                                                  │
  │  TIME_WAIT: 等待 10 * rt_timeout                 │
  │  tick() 检查: 时间到了                           │
  │  clean_shutdown() → CLOSED ✓                     │
```

**为什么客户端要 TIME_WAIT?**

客户端是主动关闭方，最后一个 ACK 可能在网络中丢失。如果丢了：
- 服务器会重传 FIN
- 如果客户端已经关闭了，就没人回复这个 FIN
- 服务器会一直重传直到放弃

所以客户端多等 10 * rt_timeout 毫秒，确保如果 ACK 丢了还能重新回复。

---

## 6. 辅助模块与基础设施

### 6.1 TCPSpongeSocket —— Socket 适配层

**文件**: `libsponge/tcp_helpers/tcp_sponge_socket.hh/cc`

这是连接应用层和 TCPConnection 的桥梁。它的设计很精巧：

```
┌──────────────────────────────────────────────────────┐
│  应用层线程                  TCP 线程                  │
│                                                       │
│  write() ──→ [Unix Socket Pair] ──→ TCPConnection    │
│  read()  ←── [Unix Socket Pair] ←── .write()         │
│                                     .inbound_stream() │
│                                                       │
│                              EventLoop:               │
│                              Rule 1: 网络→TCPConnection│
│                              Rule 2: 管道→TCPConnection│
│                              Rule 3: TCPConnection→管道│
│                              Rule 4: TCPConnection→网络│
└──────────────────────────────────────────────────────┘
```

事件循环的四条规则：
1. 网络有数据到达 → 读出 → `segment_received()`
2. 应用层写了数据（通过管道） → 读出 → `TCPConnection.write()`
3. TCPConnection 有数据要给应用层 → 从 `inbound_stream()` 读出 → 写入管道
4. TCPConnection 有报文段要发 → 从 `segments_out()` 取出 → 写入网络

### 6.2 FdAdapter —— 网络适配器

- **TCPOverUDPSocketAdapter**: TCP 报文段 ↔ UDP 数据报
  - `read()`: 从 UDP 读数据报 → 解析出 TCPSegment
  - `write()`: 把 TCPSegment 序列化 → 作为 UDP 数据报发送

- **TCPOverIPv4OverTunFdAdapter**: TCP 报文段 ↔ IPv4 数据包 ↔ TUN 设备
  - `read()`: 从 TUN 读原始 IP 包 → 解析 IPv4 → 提取 TCPSegment
  - `write()`: TCPSegment → 封装 IPv4 → 写入 TUN

### 6.3 WrappingInt32 —— 序列号包装

TCP 使用 32 位环绕序列号（0 到 2^32-1 然后回到 0）。
`wrap()` 和 `unwrap()` 在 32 位序列号和 64 位绝对序列号之间转换。

### 6.4 TCPState —— 状态组合

TCP 连接的状态由 Sender + Receiver 的状态组合决定：

| TCP 状态 | Sender 状态 | Receiver 状态 |
|----------|-------------|---------------|
| LISTEN | CLOSED | LISTEN |
| SYN_SENT | SYN_SENT | LISTEN |
| ESTABLISHED | SYN_ACKED | SYN_RECV |
| FIN_WAIT_1 | FIN_SENT | SYN_RECV |
| FIN_WAIT_2 | FIN_ACKED | SYN_RECV |
| TIME_WAIT | FIN_ACKED | FIN_RECV |
| CLOSE_WAIT | SYN_ACKED | FIN_RECV |
| LAST_ACK | FIN_SENT | FIN_RECV |
| CLOSED | FIN_ACKED | FIN_RECV |

---

## 7. 如何运行

### 7.1 编译

```bash
cd /home/cs144/TCP_implement/build
cmake ..
make -j4
```

### 7.2 运行回环演示（无需 sudo，推荐）

```bash
./apps/tcp_demo
```

这会在同一进程中模拟完整的 TCP 通信，详细打印每一步的状态变化。

### 7.3 运行 Echo 客户端/服务器（需要两个终端）

终端1（启动服务器）:
```bash
./apps/tcp_echo_server 1234
```

终端2（启动客户端）:
```bash
./apps/tcp_echo_client 127.0.0.1 1234
```

### 7.4 运行性能基准测试

```bash
./apps/tcp_benchmark
```

### 7.5 运行单元测试（无需 sudo）

```bash
# 所有核心模块测试（30个）
ctest -I 1,30

# 所有 FSM 连接测试
./tests/fsm_loopback
./tests/fsm_active_close
./tests/fsm_passive_close
```

---

## 8. 关键设计决策

### 8.1 分层解耦

每个模块只关心自己的职责，不越界：
- ByteStream 不知道 TCP 的存在
- StreamReassembler 不知道序列号，只用 stream_index
- TCPReceiver 不知道报文段怎么发送
- TCPSender 不知道对方发了什么数据
- TCPConnection 不实现任何传输逻辑，只做分发

### 8.2 被动驱动 vs 主动轮询

TCPConnection 没有内部定时器或线程。它完全靠外部事件驱动：
- 有数据要发？→ `write()` 被调用
- 收到报文段？→ `segment_received()` 被调用
- 时间过了？→ `tick()` 被调用

这使得测试非常容易：你可以精确控制每一个事件的时机。

### 8.3 捎带确认（Piggybacking）

每个发出的报文段都附带接收方向的信息（ackno + window_size），
减少了独立 ACK 包的数量，提高网络效率。

### 8.4 全双工设计

发送和接收是完全独立的两条流，互不干扰。
唯一的交叉点是 `send_segment()` 中附加 ACK 信息。

### 8.5 TIME_WAIT 的实现

通过 `_linger_after_streams_finish` 标志和 `_time_since_last_segment_received` 计时器实现。
`clean_shutdown()` 在每次事件处理后检查：如果双方都传完了且 linger 时间到了，就关闭连接。
