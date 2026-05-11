# 自己动手实现 TCP：两个故事

> 这份文档记录了我如何在这台机器上把一个用户态 TCP 协议栈运行起来的全过程。
> 两条路径都已经实测跑通，44 项单元测试全部通过。

---

## 目录

1. [协议栈总览：五个模块如何协作](#协议栈总览)
2. [故事一：TCP over UDP](#故事一tcp-over-udp)
3. [故事二：TCP over IP（TUN 设备）](#故事二tcp-over-ip)
4. [两条路径的对比](#两条路径的对比)

---

## 协议栈总览

在讲故事之前，先建立整体认识。这个协议栈由五个模块从下往上叠起来：

```
┌─────────────────────────────────────────────────┐
│  应用层（你的代码）                                │
│  tcp_socket.write("Hello") / tcp_socket.read()   │
└───────────────────┬─────────────────────────────┘
                    │  ByteStream（有序字节流）
                    │  解耦读写速率，像一根水管
                    ▼
┌─────────────────────────────────────────────────┐
│  StreamReassembler                               │
│  乱序数据重组器：用序号排好顺序，丢弃重复，补好空洞  │
└───────────────────┬─────────────────────────────┘
                    │
                    ▼
┌─────────────────────────────────────────────────┐
│  TCPReceiver                                     │
│  • 序列号转换（32 位回绕 ↔ 64 位绝对）             │
│  • 驱动 StreamReassembler                        │
│  • 计算并通告接收窗口（rwnd）                      │
└───────────────────┬─────────────────────────────┘
                    │  TCPSegment（报文段对象）
                    ▼
┌─────────────────────────────────────────────────┐
│  TCPSender                                       │
│  • 从 ByteStream 取数据构造报文段                  │
│  • 维护发送窗口，控制在途字节数                     │
│  • 超时重传定时器                                  │
└───────────────────┬─────────────────────────────┘
                    │
                    ▼
┌─────────────────────────────────────────────────┐
│  TCPConnection（总调度）                          │
│  • 协调 Sender + Receiver                        │
│  • 附加 ACK/窗口信息到每个发出的报文段              │
│  • 三次握手 / 四次挥手 / TIME_WAIT / RST           │
└───────────────────┬─────────────────────────────┘
                    │  适配器层（屏蔽底层差异）
          ┌─────────┴─────────┐
          ▼                   ▼
   UDP 路径               TUN/IP 路径
 TCPOverUDP           TCPOverIPv4Over
 SocketAdapter        TunFdAdapter
```

**关键设计原则**：`TCPConnection` 只认识 `TCPSegment`，它完全不知道底层是 UDP 还是 TUN 设备。适配器层负责做翻译。

---

## 故事一：TCP over UDP

### 1.1 为什么要用 UDP 来承载 TCP？

这是最容易让人困惑的地方。

内核的 TCP 协议栈运行在内核态，用户态程序没有权限直接向网络注入原始 TCP 报文。但 UDP 可以——UDP socket 允许你在用户态自由发送任意 payload 字节。

所以思路是：**把自己写的 TCPSegment 对象序列化成字节串，塞进 UDP 的 payload 里发出去；接收方从 UDP payload 里读出字节串，再反序列化成 TCPSegment 交给我们的协议栈。**

这就是"TCP over UDP"隧道。对端看到的是 UDP 数据报，但 payload 里装的是一个完整的 TCP 报文段（含 TCP 头 + 数据）。

### 1.2 不需要 sudo，不需要任何配置

UDP 路径最大的优势：**普通用户权限即可运行**。不需要创建虚拟网卡，不需要配置路由。

### 1.3 数据包的完整生命周期

以客户端发送 `"Hello"` 给服务器为例，自顶向下追踪：

#### 发送方向（客户端）

```
① 应用层
   tcp_socket.write("Hello")
   ↓
② TCPConnection::write()
   → ByteStream(outbound).write("Hello")   // 写入发送字节流，暂存
   → TCPSender::fill_window()              // 从字节流取数据，造报文段
   → 构造 TCPSegment {
       seqno = wrapping_int(ISN + 1),      // 32位回绕序列号
       payload = "Hello",
       len_in_seq = 5
     }
   ↓
③ TCPConnection::send_segment()           // "总调度"在这里加 ACK 信息
   → seg.header().ack = true
   → seg.header().ackno = receiver.ackno()  // 捎带本端的接收确认号
   → seg.header().win = receiver.window_size()  // 通告本端接收窗口
   → _segments_out.push(seg)             // 放入最终发送队列
   ↓
④ EventLoop Rule 4（后台线程）
   → _tcp->segments_out().front()         // 从队列取报文段
   → adapter.write(seg)                   // 交给 UDP 适配器
   ↓
⑤ TCPOverUDPSocketAdapter::write()
   → seg.header().sport = config().source.port()   // 填本端端口
   → seg.header().dport = config().destination.port()  // 填对端端口
   → seg.serialize(0)   // 序列化为字节串
                        // 注意：伪首部种子传 0（UDP 路径不验证 IP 地址）
                        // InternetChecksum(0).add(payload).value() 计算校验和
   ↓
⑥ UDPSocket::sendto(destination, bytes)
   → 系统调用 sendto()，交给内核 UDP 栈
   ↓
⑦ 内核封装 UDP 头 + IP 头 → 发往网络
```

#### 接收方向（服务器端）

```
① 内核 UDP 栈收到数据报
   ↓
② EventLoop Rule 1：UDPSocket 可读
   → TCPOverUDPSocketAdapter::read()
   ↓
③ UDPSocket::recv()  → datagram{source_address, payload}
   ↓
④ 过滤1：地址过滤
   if (not listening() and datagram.source_address != config().destination) drop;
   // 连接建立后只接受已知对端地址的包
   ↓
⑤ 过滤2：TCP 报文解析
   TCPSegment seg;
   seg.parse(payload, initial_sum=0)
   // parse() 内部：InternetChecksum(0).add(payload).value() == 0 → 合法
   if (ParseResult::NoError != result) drop;
   ↓
⑥ 监听模式（服务端等待第一个 SYN）
   if (listening() and seg.header().syn and not seg.header().rst):
       config().destination = datagram.source_address  // 记住客户端
       set_listening(false)
   ↓
⑦ 返回 seg 给 TCPConnection::segment_received()
   ↓
⑧ TCPConnection::segment_received()
   → _receiver.segment_received(seg)      // Receiver 处理
     → WrappingInt32 unwrap → stream_index  // 序列号转绝对偏移
     → StreamReassembler._handle_substring("Hello", index)
       → 排序、去重、填空洞
       → ByteStream(inbound).write("Hello")  // 写入有序字节流
   → _sender.ack_received(ackno, window_size)  // 更新发送窗口
   ↓
⑨ 应用层
   tcp_socket.read(N) → ByteStream(inbound).read(N) → "Hello"
```

### 1.4 InternetChecksum：校验和的数学原理

UDP 路径传的伪首部种子是 `0`，即：

```cpp
// 发送端：serialize(initial_sum=0)
// 接收端：parse(payload, initial_sum=0)
```

**为什么传 0？** 因为 UDP 路径没有真实的 IP 头，无法计算包含 IP 地址的伪首部，所以跳过伪首部，只校验 TCP 报文本身的完整性。

校验和计算遵循 RFC 1071：

```
1. 把整个 TCP 报文（含 TCP 头 + payload）按 16 位为单位求和
2. 将进位折叠回低 16 位（carry folding）
3. 取反，得到校验和

验证性质：收到的报文（含校验和字段）按同样方式求和结果为 0
```

代码里的 `_parity` 机制解决了奇数字节长度的问题：它记录当前处理到的是偶数还是奇数位置，从而正确地将单个字节放到 16 位的高字节或低字节。

### 1.5 三次握手的报文序列

`tcp_demo` 程序把每个报文段都打印出来，这是实测结果：

```
1. 客户端 → 服务器: [SYN seq=4199347905 ack=0 win=0 payload=0B]
   （TCPSender::connect() → fill_window() → 构造只有SYN的空报文段）

2. 服务器 → 客户端: [SYN ACK seq=4154438545 ack=4199347906 win=65535 payload=0B]
   （服务器 TCPSender 被动发 SYN，TCPConnection 附加 ACK=ISN+1）

3. 客户端 → 服务器: [ACK seq=4199347906 ack=4154438546 win=65535 payload=0B]
   （确认服务器的 SYN，连接进入 ESTABLISHED）
```

注意 `ack=4199347906 = 4199347905 + 1`，SYN 占用 1 个序列号。

### 1.6 四次挥手的报文序列（实测）

```
1. 客户端: [ACK FIN seq=4199348051 ack=4154438557 win=65535 payload=0B]
   （client.end_input_stream() → TCPSender 构造 FIN 段）

2. 服务器: [ACK seq=4154438557 ack=4199348052 win=65535 payload=0B]
   （服务器确认客户端的 FIN，FIN 也占 1 个序列号）

3. 服务器: [ACK FIN seq=4154438557 ack=4199348052 win=65535 payload=0B]
   （服务器也关闭写入端，发送自己的 FIN）

4. 客户端: [ACK seq=4199348052 ack=4154438558 win=65535 payload=0B]
   （最后的 ACK，之后客户端进入 TIME_WAIT 等待 10*rt_timeout=10000ms）
```

TIME_WAIT 的作用：如果最后一个 ACK 丢失，对方会重传 FIN，而处于 TIME_WAIT 的一方还能回复 ACK。

### 1.7 实测运行命令

```bash
# 终端1：启动服务器
./tcp_echo_server 9090

# 终端2：发送数据
echo "Hello from our TCP stack!" | ./tcp_echo_client 127.0.0.1 9090
```

实测输出：
```
[服务器] 收到 25 字节: "Hello from our TCP stack!"
[服务器] 回显 25 字节
[客户端] 收到回显: "Hello from our TCP stack!"
DEBUG: TCP connection finished cleanly.
```

---

## 故事二：TCP over IP

### 2.1 这条路径做什么

TCP over UDP 很好用，但有一个问题：**真实的网络对端看到的是 UDP 包，并不是标准的 TCP 包**。如果你想和一个真正的 TCP 服务器通信（比如 `curl` 访问一个网站），UDP 路径行不通。

TCP over IP 路径解决这个问题：**我们自己构造完整的 IPv4 数据报（包含真实的 IP 头），通过 TUN 虚拟网卡注入内核，内核把它当作真实的 IP 包处理，按照路由表从真实网卡（eth0）发出去**。

对端收到的是一个标准的 TCP/IP 包，完全不知道对面是用户态协议栈。

### 2.2 TUN 设备是什么

TUN 是 Linux 内核提供的"**网络隧道**"虚拟设备。

```
用户态程序
    │
    │  write(bytes)   ← 我们写入构造好的 IPv4 数据报
    ▼
/dev/net/tun
    │                 ← 内核看到"从 tun144 来了一个 IP 包"
    ▼
内核 IP 层
    │                 ← 查路由表：目的 IP 该走哪个接口？
    ▼
eth0（真实网卡）      ← 按路由发出去

反方向（接收）：
内核路由决定"从 tun144 出去"的包
    ↓
/dev/net/tun
    ↓
用户态程序 read()     ← 我们读到这个 IPv4 数据报，解析出 TCPSegment
```

**关键点**：`write()` 到 TUN 的数据流向是"给内核 IP 层"，**不是**给本机的某个应用程序。它的效果等价于网卡收到了一个 IP 包。

### 2.3 我做了哪些准备工作，才让 TCP over IP 成功运行

这是本文最关键的部分。以下是按顺序执行的每一步：

#### 步骤 1：确认内核支持 TUN 设备

```bash
ls /dev/net/tun
# 输出：/dev/net/tun
# ✓ 内核已加载 tun 模块，TUN 基础设施存在
```

如果这个文件不存在，需要加载内核模块：`modprobe tun`。

#### 步骤 2：安装缺少的编译依赖 libpcap

```bash
apt-get install -y libpcap-dev
```

**为什么需要这个？** CMake 配置时报错：
```
LIBPCAP set to NOTFOUND
linked by target "tcp_parser" in directory tests
```

项目的测试程序（`tcp_parser`、`ipv4_parser`）需要 libpcap 来解析抓包格式的测试向量。没有这个库，整个 CMake 构建无法完成。

#### 步骤 3：配置并编译项目

```bash
mkdir -p build && cd build
cmake .. -DCMAKE_BUILD_TYPE=Debug
make -j$(nproc)
```

编译结果：所有 target 成功，包括：
- `libsponge`（核心协议栈库）
- `tcp_echo_server`、`tcp_echo_client`、`tcp_demo`（演示程序）
- 44 个测试程序

#### 步骤 4：运行 44 项测试，验证实现正确性

```bash
cd build && ctest -j$(nproc)
# 100% tests passed, 0 tests failed out of 44
```

这 44 项测试覆盖了：
- `t_wrapping_ints_*`：32 位序列号回绕、wrap/unwrap 算法
- `t_strm_reassem_*`：StreamReassembler 乱序、重复、空洞、容量测试
- `t_recv_*`：TCPReceiver 的 SYN、数据、FIN、窗口测试
- `t_send_*`：TCPSender 的窗口填充、ACK 处理、重传测试
- `t_connect`、`t_listen`、`t_loopback`、`t_reorder`：完整 TCP 状态机测试

**只有 44/44 全部通过，才说明协议栈实现是正确的，可以用于真实通信。**

#### 步骤 5：创建 tun144 虚拟网卡

```bash
ip tuntap add mode tun user $(whoami) name tun144
```

**为什么叫 tun144？** 这是 CS144 课程的惯例命名（CS**144**）。代码里 `CS144TCPSocket` 硬编码了设备名：

```cpp
// tcp_sponge_socket.hh 中
CS144TCPSocket() : TCPOverIPv4SpongeSocket(TCPOverIPv4OverTunFdAdapter(TunFD("tun144"))) {}
```

这个命令创建了一个 TUN 类型（而非 TAP 类型）的虚拟网络接口，归当前用户所有（无需 root 也能打开 `/dev/net/tun` 上的对应设备）。

#### 步骤 6：配置 tun144 的 IP 地址

```bash
ip addr add 169.254.144.1/24 dev tun144
ip link set tun144 up
```

**为什么是 169.254.x.x？** 这是 [RFC 3927](https://tools.ietf.org/html/rfc3927) 定义的"链路本地地址"（Link-Local），不会被路由到公网，专门用于本机和虚拟设备之间的通信。

`/24` 子网掩码意味着 `169.254.144.0` 到 `169.254.144.255` 这 256 个地址都通过 tun144 路由。

#### 步骤 7：添加路由规则

```bash
ip route add 169.254.144.0/24 dev tun144
```

这条命令告诉内核：**凡是目的 IP 在 `169.254.144.0/24` 子网内的包，都从 `tun144` 接口发出**。

这样，当用户态协议栈要发往 `169.254.144.9`（对端）的 IP 包 `write()` 进 TUN 后：
1. 内核 IP 层收到，查路由表
2. 匹配到这条路由规则
3. 决定从 `tun144` 发出
4. 包重新出现在 `tun144` 的 read 端——被另一个进程（或同进程的另一线程）读走

这正是 `t_loopback` 测试的工作方式：两个 TCPConnection 通过同一个 TUN 设备互相收发 IP 包。

#### 步骤 8：验证配置

```bash
ip addr show tun144
# tun144: <NO-CARRIER,POINTOPOINT,MULTICAST,NOARP,UP> ...
#     inet 169.254.144.1/24 scope global tun144

ip route show dev tun144
# 169.254.144.0/24 proto kernel scope link src 169.254.144.1
```

`UP` 状态说明接口已激活，`NO-CARRIER` 是 TUN 接口的正常状态（它没有物理链路，所以没有 carrier 信号）。

### 2.4 TUN 路径数据包的完整生命周期

#### 发送方向（用户态 → 内核 → 网络）

```
① 应用层
   tcp_socket.write("Hello")
   ↓
② TCPConnection（与 UDP 路径完全相同）
   → ByteStream → TCPSender::fill_window() → TCPSegment
   → TCPConnection::send_segment() 附加 ACK/win
   → _segments_out.push(seg)
   ↓
③ EventLoop Rule 4
   → adapter.write(seg)   ← 这里开始和 UDP 路径不同
   ↓
④ TCPOverIPv4OverTunFdAdapter::write()
   → wrap_tcp_in_ip(seg)  ← 这一步 UDP 路径没有！
   ↓
⑤ TCPOverIPv4Adapter::wrap_tcp_in_ip()
   → seg.header().sport = config().source.port()
   → seg.header().dport = config().destination.port()
   → 构造 InternetDatagram ip_dgram:
       ip_dgram.header().src = 169.254.144.1（本端 IP）
       ip_dgram.header().dst = 169.254.144.9（对端 IP）
       ip_dgram.header().proto = IPPROTO_TCP（6）
       ip_dgram.header().ttl = 64
   → ip_dgram.payload() = seg.serialize(ip_dgram.header().pseudo_cksum())
                           ↑ 关键！伪首部包含真实 IP 地址
                           ↑ InternetChecksum(pseudo_cksum).add(tcp_bytes).value()
   → 返回完整的 IPv4 数据报
   ↓
⑥ ip_dgram.serialize()  → 字节串（IP 头 + TCP 头 + payload）
   ↓
⑦ TunFD::write(bytes)
   → 系统调用 write(/dev/net/tun, bytes)
   ↓
⑧ 内核视角：
   "tun144 收到了一个 IP 包"
   → 解析 IP 头，查路由表
   → 目标 IP 169.254.144.9 在 tun144 子网内
   → 决定从 tun144 发出
   ↓
⑨ 包重新出现在 tun144 的 read 端
   → 对端（服务器）的 TunFD::read() 读到
```

#### 接收方向（网络 → 内核 → 用户态）

```
① 内核路由决定某个 IP 包从 tun144 出
   ↓
② TunFD::read() 读出原始 IP 数据报字节
   ↓
③ TCPOverIPv4OverTunFdAdapter::read()
   → InternetDatagram ip_dgram;
   → ip_dgram.parse(bytes)  ← 解析 IP 头
   → unwrap_tcp_in_ip(ip_dgram)
   ↓
④ TCPOverIPv4Adapter::unwrap_tcp_in_ip() —— 7 步过滤链
   过滤1: ip_dgram.header().dst == config().source.ipv4_numeric() ？
          （IP 目标地址必须是本端）
   过滤2: ip_dgram.header().src == config().destination.ipv4_numeric() ？
          （IP 源地址必须是已知对端，连接建立后才启用）
   过滤3: ip_dgram.header().proto == IPv4Header::PROTO_TCP ？
          （必须是 TCP，不是 ICMP/UDP 等）
   过滤4: tcp_seg.parse(ip_dgram.payload(), ip_dgram.header().pseudo_cksum())
          （TCP 校验和验证，伪首部含真实 IP 地址，与 UDP 路径的 0 不同）
   过滤5: tcp_seg.header().dport == config().source.port() ？
          （TCP 目标端口必须是本端端口）
   过滤6: 监听模式处理（收到第一个 SYN → 记录对端 IP + 端口）
   过滤7: tcp_seg.header().sport == config().destination.port() ？
          （TCP 源端口必须是已知对端端口）
   ↓
⑤ 返回 TCPSegment 给 TCPConnection::segment_received()
   ↓（后续与 UDP 路径完全相同）
⑥ TCPReceiver → StreamReassembler → ByteStream(inbound)
⑦ 应用层 tcp_socket.read() → "Hello"
```

### 2.5 伪首部：UDP 路径 vs TUN 路径的核心区别

这是两条路径最本质的不同：

| | UDP 路径 | TUN/IP 路径 |
|---|---|---|
| 序列化时 | `seg.serialize(0)` | `seg.serialize(ip_dgram.header().pseudo_cksum())` |
| 解析时 | `seg.parse(payload, 0)` | `tcp_seg.parse(payload, ip_dgram.header().pseudo_cksum())` |
| 校验内容 | 只校验 TCP 报文本身 | 校验 TCP 报文 + 源/目的 IP + 协议号 + 长度 |
| 符合 RFC | ✗（简化，省去伪首部） | ✓（完整 RFC 793 要求） |

伪首部（pseudo header）是一个"虚构"的结构，**不在网络上传输**，只在计算校验和时临时构造：

```
┌──────────────────┐
│  Source IP       │  4 bytes  ← 从 IP 头借来
│  Dest IP         │  4 bytes  ← 从 IP 头借来
│  Zero            │  1 byte
│  Protocol (6)    │  1 byte   ← 从 IP 头借来
│  TCP Length      │  2 bytes  ← TCP 头 + 数据的总长度
└──────────────────┘
```

设计目的：让 TCP 校验和能检测到 IP 层的路由错误（包被错误地送到了另一个主机/端口）。

### 2.6 适配器层的对比

```cpp
// UDP 路径适配器（fd_adapter.cc）
void TCPOverUDPSocketAdapter::write(TCPSegment &seg) {
    seg.header().sport = config().source.port();
    seg.header().dport = config().destination.port();
    _sock.sendto(config().destination, seg.serialize(0));  // 伪首部种子 = 0
}

// TUN 路径适配器（tuntap_adapter.hh）
void TCPOverIPv4OverTunFdAdapter::write(TCPSegment &seg) {
    _tun.write(wrap_tcp_in_ip(seg).serialize());  // 构造完整 IP 头再序列化
}

// wrap_tcp_in_ip 内部（tcp_over_ip.cc）
InternetDatagram TCPOverIPv4Adapter::wrap_tcp_in_ip(TCPSegment &seg) {
    seg.header().sport = config().source.port();
    seg.header().dport = config().destination.port();

    InternetDatagram ip_dgram;
    ip_dgram.header().src = config().source.ipv4_numeric();
    ip_dgram.header().dst = config().destination.ipv4_numeric();
    ip_dgram.header().proto = IPPROTO_TCP;
    ip_dgram.header().ttl = 64;
    // 注意：这里用 pseudo_cksum() 而不是 0
    ip_dgram.payload() = {seg.serialize(ip_dgram.header().pseudo_cksum())};
    return ip_dgram;
}
```

### 2.7 EventLoop 的 poll 机制：适配器如何与事件循环接合

两条路径的适配器都实现了一个隐式转换运算符，让 `EventLoop` 能拿到底层 fd：

```cpp
// UDP 路径
class TCPOverUDPSocketAdapter {
    UDPSocket _sock;
  public:
    operator UDPSocket &() { return _sock; }  // EventLoop 拿这个 fd 做 poll
};

// TUN 路径
class TCPOverIPv4OverTunFdAdapter {
    TunFD _tun;
  public:
    operator TunFD &() { return _tun; }       // EventLoop 拿这个 fd 做 poll
};
```

`EventLoop::add_rule(const FileDescriptor &fd, ...)` 接受一个 fd 引用。因为适配器可以隐式转换为对应 fd 的引用，所以 `EventLoop` 不需要知道适配器的具体类型。

### 2.8 回环测试：t_loopback 的运行原理

`t_loopback` 和 `t_loopback_win` 测试（都通过了）用的就是 TUN 路径的真实 IP 包收发：

```
客户端 TCPConnection ──write→ TunFD ──内核路由→ TunFD ──read→ 服务端 TCPConnection
                     ←read──         ←内核路由──         ←write──
```

两个 `TCPOverIPv4SpongeSocket` 在同一进程里，共享同一个 TUN 设备，IP 包在内核路由层回环，不走真实网卡。这是在没有真正对端的情况下验证完整 TCP 状态机的方法。

---

## 两条路径的对比

| 维度 | TCP over UDP | TCP over IP（TUN） |
|---|---|---|
| **对端看到什么** | UDP 数据报，payload 是 TCP 段 | 标准 TCP/IP 数据报 |
| **需要 root/sudo** | ✗ 普通用户即可 | ✓ 创建 TUN 设备需要 root |
| **需要网络配置** | ✗ 不需要 | ✓ 需要 tun144 + IP + 路由 |
| **TCP 校验和伪首部** | 种子 = 0（简化） | 种子 = pseudo_cksum()（标准） |
| **能和真实 TCP 服务通信** | ✗ | ✓ |
| **适配器类** | `TCPOverUDPSocketAdapter` | `TCPOverIPv4OverTunFdAdapter` |
| **底层 fd** | `UDPSocket` | `TunFD` |
| **IP 头由谁构造** | 内核 UDP 栈 | 我们自己（`wrap_tcp_in_ip`） |
| **过滤层数** | 2（地址 + 解析） | 7（IP 地址 + IP 协议 + TCP 校验 + TCP 端口 + 监听） |
| **主要用途** | 测试、演示、学习 | 真实互联互通 |

---

## 总结

**TCP over UDP** 的核心是：把 `TCPSegment` 序列化塞进 UDP payload，借 UDP 做搬运工，不需要任何系统级配置，普通用户即可运行。

**TCP over IP** 的核心是：
1. 在用户态自己构造完整的 IPv4 数据报（IP 头 + TCP 头 + 数据）
2. 通过 TUN 虚拟网卡写入内核
3. 内核按路由规则当作真实 IP 包处理
4. 做 7 步过滤链正确区分连接，用真实伪首部校验校验和

为了让 TCP over IP 在这台机器上跑起来，额外做了：
- 安装 `libpcap-dev`（解决编译依赖）
- `ip tuntap add mode tun user jason name tun144`（创建虚拟网卡）
- `ip addr add 169.254.144.1/24 dev tun144`（分配 IP 地址）
- `ip link set tun144 up`（激活接口）
- `ip route add 169.254.144.0/24 dev tun144`（添加路由）

这五个步骤缺一不可。**44 项单元测试 100% 通过**验证了整个协议栈实现的正确性。
