# 用户空间 TCP 协议栈实现

从零实现一个完整的用户空间 TCP 协议栈，不依赖操作系统内核的 TCP，在用户态完成可靠传输、流量控制、超时重传和连接管理。

## 项目特点

- **纯用户空间实现**：所有 TCP 逻辑（握手、重传、流控、关闭）均在用户态完成
- **五大核心模块**：ByteStream → StreamReassembler → TCPReceiver → TCPSender → TCPConnection
- **真实网络通信**：通过 UDP Socket 封装自定义 TCP 报文段，实现跨主机通信
- **完整生命周期**：三次握手、数据传输、四次挥手、TIME_WAIT 全部实现
- **44 项自动化测试**：覆盖每个模块的单元测试 + 连接状态机测试
- **高性能**：吞吐量可达 ~2.7 Gbit/s

## 项目结构

```
TCP_implement/
├── CMakeLists.txt                 # 顶层构建配置
├── TCP_STACK_GUIDE.md             # 五模块协作详解文档
│
├── apps/                          # 应用程序
│   ├── tcp_demo.cc                # 回环演示：在同一进程中模拟完整 TCP 通信
│   ├── tcp_echo_server.cc         # Echo 服务器：基于自定义 TCP over UDP
│   ├── tcp_echo_client.cc         # Echo 客户端：基于自定义 TCP over UDP
│   └── tcp_benchmark.cc           # 性能基准测试
│
├── libsponge/                     # 核心库
│   ├── byte_stream.cc/hh         #  [模块1] ByteStream — 有序字节流缓冲区
│   ├── stream_reassembler.cc/hh  #  [模块2] StreamReassembler — 乱序数据重组器
│   ├── tcp_receiver.cc/hh        #  [模块3] TCPReceiver — 接收报文段、序列号转换
│   ├── tcp_sender.cc/hh          #  [模块4] TCPSender — 构造报文段、窗口管理、超时重传
│   ├── tcp_connection.cc/hh      #  [模块5] TCPConnection — 总调度，协调收发与生命周期
│   ├── wrapping_integers.cc/hh   #  32 位环绕序列号 ↔ 64 位绝对序列号转换
│   │
│   ├── tcp_helpers/               # TCP 基础设施
│   │   ├── tcp_segment.cc/hh     #   TCP 报文段（头部 + 载荷）
│   │   ├── tcp_header.cc/hh      #   TCP 头部解析/序列化
│   │   ├── tcp_sponge_socket.cc/hh #  Socket 适配层（多线程事件循环）
│   │   ├── tcp_state.cc/hh       #   TCP 状态机定义
│   │   ├── tcp_config.hh         #   配置参数（窗口大小、超时等）
│   │   ├── fd_adapter.cc/hh      #   文件描述符适配器（UDP/TUN）
│   │   ├── tcp_over_ip.cc/hh     #   TCP over IPv4 封装
│   │   ├── ipv4_header.cc/hh     #   IPv4 头部解析
│   │   ├── ipv4_datagram.cc/hh   #   IPv4 数据报
│   │   ├── lossy_fd_adapter.hh   #   丢包模拟适配器
│   │   └── tuntap_adapter.cc/hh  #   TUN/TAP 设备适配器
│   │
│   └── util/                      # 通用工具库
│       ├── socket.cc/hh          #   Socket 封装
│       ├── address.cc/hh         #   网络地址
│       ├── eventloop.cc/hh       #   事件循环
│       ├── file_descriptor.cc/hh #   文件描述符基类
│       ├── buffer.cc/hh          #   缓冲区
│       ├── parser.cc/hh          #   二进制解析器
│       ├── tun.cc/hh             #   TUN 设备操作
│       └── util.cc/hh            #   错误处理等工具
│
├── tests/                         # 44 项自动化测试
│   ├── byte_stream_*.cc          #   ByteStream 测试（5 项）
│   ├── fsm_stream_reassembler_*.cc #  StreamReassembler 测试（8 项）
│   ├── wrapping_integers_*.cc    #   WrappingIntegers 测试（4 项）
│   ├── recv_*.cc                 #   TCPReceiver 测试（6 项）
│   ├── send_*.cc                 #   TCPSender 测试（7 项）
│   ├── tcp_parser.cc / ipv4_parser.cc # TCP/IP 解析器测试（2 项）
│   └── fsm_*.cc                  #   TCPConnection 状态机测试（12 项）
│
└── etc/                           # 构建配置
    ├── build_defs.cmake
    ├── build_type.cmake
    ├── cflags.cmake
    └── tests.cmake                # 测试定义
```

## 五大核心模块

```
应用层 write("Hello")
    │
    ▼
┌─────────────────────────────────────────────────────────┐
│                  TCPConnection (模块5)                    │
│                     总调度员                              │
│                                                          │
│  ┌──────────── 发送方向 ────────────┐                    │
│  │ ByteStream ──→ TCPSender         │                    │
│  │  (模块1)       (模块4)           │                    │
│  │  有序字节流     构造报文段         │                    │
│  │                填充窗口           │                    │
│  │                超时重传           │                    │
│  └──────────────────────────────────┘                    │
│                                                          │
│  ┌──────────── 接收方向 ────────────┐                    │
│  │ TCPReceiver ──→ StreamReassembler ──→ ByteStream     │
│  │  (模块3)        (模块2)               (模块1)        │
│  │  序列号转换      乱序重组              有序交付        │
│  └──────────────────────────────────┘                    │
└─────────────────────────────────────────────────────────┘
    │
    ▼
  网络层（UDP 数据报 / IP 数据包）
```

| 模块 | 文件 | 职责 |
|------|------|------|
| ByteStream | `byte_stream.cc/hh` | 固定容量的 FIFO 字节流，发送和接收各一个 |
| StreamReassembler | `stream_reassembler.cc/hh` | 将乱序到达的数据片段按正确顺序重组 |
| TCPReceiver | `tcp_receiver.cc/hh` | 解析报文段，32 位序列号 → 64 位流索引，驱动重组 |
| TCPSender | `tcp_sender.cc/hh` | 从字节流取数据构造报文段，管理发送窗口和超时重传 |
| TCPConnection | `tcp_connection.cc/hh` | 组合 Sender + Receiver，管理连接生命周期 |

## 环境要求

| 依赖 | 最低版本 | 说明 |
|------|---------|------|
| Linux | Ubuntu 20.04+ | 需要 Linux 系统 |
| g++ | 8.0+ | 支持 C++17 |
| CMake | 3.10+ | 构建系统 |
| make | - | 编译工具 |
| libpcap-dev | - | 网络包解析（测试用） |

### 安装依赖（Ubuntu/Debian）

```bash
sudo apt update
sudo apt install -y build-essential cmake libpcap-dev
```

## 编译

```bash
# 创建构建目录并编译
cd TCP_implement
mkdir -p build && cd build
cmake ..
make -j$(nproc)
```

支持的构建类型：

```bash
cmake .. -DCMAKE_BUILD_TYPE=Release    # 全优化（默认）
cmake .. -DCMAKE_BUILD_TYPE=Debug      # 调试模式
cmake .. -DCMAKE_BUILD_TYPE=RelASan    # Release + 地址/未定义行为检测
cmake .. -DCMAKE_BUILD_TYPE=DebugASan  # Debug + 检测器
```

## 使用说明

### 1. 回环演示（推荐先运行）

在同一进程中模拟两个 TCP 端点的完整通信过程，无需网络配置：

```bash
./apps/tcp_demo
```

输出展示完整的 TCP 生命周期：
- **三次握手**：SYN → SYN+ACK → ACK，双方进入 ESTABLISHED
- **数据传输**：客户端发送 → 服务器接收确认 → 服务器回显 → 客户端确认
- **四次挥手**：FIN → ACK → FIN → ACK，经过 TIME_WAIT 后关闭

每一步都打印报文段的 seqno、ackno、window、payload 和双方状态。

### 2. Echo 服务器/客户端（真实网络通信）

这是一个通过 UDP 传输自定义 TCP 报文段的网络应用，两个终端分别运行：

**终端 1 — 启动服务器**：

```bash
./apps/tcp_echo_server <端口号>
# 例如：
./apps/tcp_echo_server 9090
```

**终端 2 — 启动客户端**：

```bash
./apps/tcp_echo_client <服务器IP> <端口号>
# 例如：
./apps/tcp_echo_client 127.0.0.1 9090
```

客户端启动后，输入任意文本回车，服务器会原样回显。输入 `quit` 退出。

> 注意：这里走的是我们自己实现的 TCP 协议栈，不是操作系统的 TCP。
> TCP 报文段被封装在 UDP 数据报中传输，UDP 只充当"哑管道"。

### 3. 性能基准测试

```bash
./apps/tcp_benchmark
```

测量协议栈的 CPU 受限吞吐量（通常 > 2 Gbit/s）。

## 运行测试

```bash
cd build

# 运行全部 44 项测试
ctest --output-on-failure

# 按模块运行
ctest -R t_byte_stream          # ByteStream（5 项）
ctest -R t_strm_reassem         # StreamReassembler（8 项）
ctest -R t_wrapping_ints        # WrappingIntegers（4 项）
ctest -R t_recv                 # TCPReceiver（6 项）
ctest -R t_send                 # TCPSender（7 项）
ctest -R "t_active_close|t_passive_close|t_ack_rst|t_connect|t_listen|t_loopback|t_reorder|t_retx|t_winsize"
                                # TCPConnection FSM（12 项）
```

## 数据流路径

一条消息从发送到接收的完整路径：

```
发送方应用层 write("Hello")
  → ByteStream (outbound) 写入缓冲区
  → TCPSender.fill_window() 从流中取数据，构造报文段
  → TCPConnection.send_segment() 附加 ACK/窗口信息（捎带确认）
  → FdAdapter 封装为 UDP 数据报发出
  ──── 网络传输 ────
  → FdAdapter 解析出 TCP 报文段
  → TCPConnection.segment_received() 分发
  → TCPReceiver.segment_received() 序列号转换（32位→64位）
  → StreamReassembler.push_substring() 重组乱序数据
  → ByteStream (inbound) 写入有序字节流
  → 接收方应用层 read() 取出 "Hello"
```

## 更多文档

- [TCP_STACK_GUIDE.md](TCP_STACK_GUIDE.md) — 五模块协作详解，包含序列号转换、窗口机制、状态机等所有细节
