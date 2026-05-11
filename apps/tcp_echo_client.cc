// ============================================================================
// TCP Echo Client —— 使用自定义 TCP 协议栈的经典网络通信示例
//
// 这个程序演示了如何使用我们自己实现的 TCP 协议栈（五个模块）进行网络通信。
// 它连接到 Echo 服务器，发送用户输入的消息，接收服务器回显的数据。
//
// 关键点：这里走的是 **我们自己写的 TCP 协议**，不是操作系统内核的 TCP。
// ============================================================================

#include "tcp_config.hh"
#include "tcp_sponge_socket.hh"

#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>

using namespace std;

static void show_usage(const char *argv0) {
    cout << "用法: " << argv0 << " <server_ip> <port>\n"
         << "  连接到 TCP Echo 服务器\n"
         << "  例如: " << argv0 << " 127.0.0.1 1234\n";
}

int main(int argc, char **argv) {
    try {
        if (argc != 3) {
            show_usage(argv[0]);
            return EXIT_FAILURE;
        }

        const string server_ip = argv[1];
        const string port = argv[2];

        // === 第一步：配置 TCP 和网络适配器参数 ===
        TCPConfig tcp_config;
        tcp_config.recv_capacity = 65535;
        tcp_config.send_capacity = 65535;

        FdAdapterConfig adapter_config;
        adapter_config.destination = {server_ip, port};  // 目标地址

        // === 第二步：创建基于 UDP 的自定义 TCP Socket ===
        //
        // 为什么要用 UDP 承载 TCP？
        //   操作系统的 TCP 协议栈运行在内核层，用户态程序无法直接注入原始 TCP 报文。
        //   但 UDP 套接字可以在用户态自由收发任意 payload，因此这里把我们自己实现的
        //   TCP 报文段（TCPSegment）序列化后塞进 UDP 的 payload 传输，
        //   接收方再从 UDP payload 里解析出 TCP 报文段交给我们的协议栈处理。
        //   这是一种"TCP over UDP"隧道，让用户态 TCP 实现得以运行。
        //
        // 对象构造分三层（由内到外）：
        //
        //   ① UDPSocket udp_sock
        //      最底层：操作系统提供的真实 UDP 套接字，负责在网络上收发 UDP 数据报。
        //
        //   ② TCPOverUDPSocketAdapter(move(udp_sock))
        //      中间层（适配器）：接管 UDPSocket 的所有权（move 语义，避免拷贝）。
        //      提供两个关键方法：
        //        - read()  : 从 UDP payload 中解析 TCPSegment，并过滤不相关的数据报
        //        - write() : 把 TCPSegment 序列化后写入 UDP payload 发送出去
        //      相当于把"UDP 收发接口"翻译成"TCP 报文段收发接口"。
        //
        //   ③ TCPSpongeSocket<TCPOverUDPSocketAdapter>  (即 TCPOverUDPSpongeSocket)
        //      最外层（完整 TCP socket）：
        //        - 内部持有我们实现的 TCPConnection（含 TCPSender + TCPReceiver）
        //        - 用 socketpair() 创建一对 Unix 域套接字作为"应用 ↔ TCP线程"的管道
        //        - 启动后台线程运行事件循环，处理四条 I/O 规则（见 _initialize_TCP）
        //        - 对外暴露类似标准 socket 的 connect/read/write 接口
        //      用户代码只需操作这一层，底层的 TCP 状态机、重传、流量控制全部透明。
        UDPSocket udp_sock;
        TCPOverUDPSpongeSocket tcp_socket(TCPOverUDPSocketAdapter(move(udp_sock)));

        // === 第三步：主动连接服务器 ===
        // 内部流程（三次握手）：
        //   1. TCPConnection.connect() → TCPSender.fill_window() 发送 SYN
        //   2. TCPSpongeSocket 事件循环等待 SYN+ACK
        //   3. 收到 SYN+ACK → segment_received() → 发送 ACK
        //   4. 进入 ESTABLISHED 状态，函数返回
        cout << "[客户端] 正在连接 " << server_ip << ":" << port << " ...\n";
        tcp_socket.connect(tcp_config, adapter_config);
        cout << "[客户端] 连接成功！输入消息回车发送，输入 quit 退出\n\n";

        // === 第四步：交互式发送和接收 ===
        string input;
        while (true) {
            cout << "> ";
            if (!getline(cin, input) || input == "quit") {
                break;
            }

            if (input.empty()) {
                continue;
            }

            // 通过我们的 TCP 协议栈发送数据
            //
            // 注意：这里调用的是 FileDescriptor::write()（继承链：TCPSpongeSocket
            // → LocalStreamSocket → Socket → FileDescriptor），NOT TCPConnection::write()。
            // 实际是向 socketpair 的 fd0 端写入字节。
            //
            // 完整数据流（跨越两个线程）：
            //
            //   [应用线程]
            //   tcp_socket.write(input)
            //     └─ FileDescriptor::write() → ::write(fd0, input)
            //                                         │
            //                               socketpair 管道（内核）
            //                                         │
            //   [TCP 后台线程] EventLoop Rule2 触发（fd1 可读）
            //     └─ _thread_data.read() → ::read(fd1)
            //     └─ _tcp->write(data)   → TCPConnection::write()
            //          └─ _sender.stream_in().write(data) → ByteStream（出方向缓冲）
            //          └─ _sender.fill_window()           → 构造 TCPSegment
            //          └─ send_segment()                  → 附加 ACK/win → _segments_out
            //   EventLoop Rule4 触发（_datagram_adapter 可写）
            //     └─ adapter.write(seg) → seg.serialize() → UDPSocket::sendto() → 网络
            tcp_socket.write(input);
            cout << "[客户端] 已发送 " << input.size() << " 字节\n";

            // 等待服务器回显
            // 数据流经：网络 → UDP → TCPConnection → TCPReceiver → StreamReassembler → ByteStream
            string reply = tcp_socket.read(input.size() + 1024);
            cout << "[客户端] 收到回显: \"" << reply << "\"\n\n";
        }

        // === 第五步：关闭连接 ===
        // 触发四次挥手
        cout << "[客户端] 正在关闭连接...\n";
        tcp_socket.wait_until_closed();
        cout << "[客户端] 连接已关闭\n";

    } catch (const exception &e) {
        cerr << "[客户端] 异常: " << e.what() << endl;
        return EXIT_FAILURE;
    }

    return EXIT_SUCCESS;
}
