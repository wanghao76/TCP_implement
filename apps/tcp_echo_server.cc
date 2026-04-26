// ============================================================================
// TCP Echo Server —— 使用自定义 TCP 协议栈的经典网络通信示例
//
// 这个程序演示了如何使用我们自己实现的 TCP 协议栈（五个模块）进行网络通信。
// 它是一个回显服务器：收到客户端发来的数据后，原样返回（echo）。
//
// 关键点：这里走的是 **我们自己写的 TCP 协议**，不是操作系统内核的 TCP。
// 传输层使用 UDP 作为"哑管道"，TCP 报文段被封装在 UDP 数据报中传输。
//
// 五个模块的协作路径：
//   客户端数据 → [UDP收到] → TCPConnection.segment_received()
//                               → TCPReceiver → StreamReassembler → ByteStream(inbound)
//   应用层读取 ← ByteStream(inbound).read()
//   应用层写入 → ByteStream(outbound).write() → TCPSender.fill_window()
//                               → TCPConnection.send_segment() → [UDP发出]
// ============================================================================

#include "tcp_config.hh"
#include "tcp_sponge_socket.hh"

#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>

using namespace std;

static void show_usage(const char *argv0) {
    cout << "用法: " << argv0 << " <port>\n"
         << "  启动一个 TCP Echo 服务器，监听指定端口\n"
         << "  例如: " << argv0 << " 1234\n";
}

int main(int argc, char **argv) {
    try {
        if (argc != 2) {
            show_usage(argv[0]);
            return EXIT_FAILURE;
        }

        const string port = argv[1];

        // === 第一步：配置 TCP 和网络适配器参数 ===
        TCPConfig tcp_config;
        tcp_config.recv_capacity = 65535;    // 接收缓冲区容量
        tcp_config.send_capacity = 65535;    // 发送缓冲区容量

        FdAdapterConfig adapter_config;
        adapter_config.source = {"0", port}; // 监听所有地址的指定端口

        // === 第二步：创建基于 UDP 的自定义 TCP Socket ===
        // 这里的关键：
        //   UDPSocket 只是一个"哑管道"，负责在网络上搬运原始字节
        //   我们的 TCP 协议栈（五个模块）在用户空间完成所有 TCP 逻辑：
        //   三次握手、流量控制、拥塞控制、可靠传输、四次挥手
        UDPSocket udp_sock;
        udp_sock.bind(adapter_config.source);

        TCPOverUDPSpongeSocket tcp_socket(TCPOverUDPSocketAdapter(move(udp_sock)));

        // === 第三步：监听并等待客户端连接 ===
        // 内部流程：
        //   1. TCPSpongeSocket 启动事件循环，等待收到 SYN
        //   2. 收到 SYN → segment_received() → TCPReceiver 进入 SYN_RECV
        //   3. TCPSender 被动发送 SYN+ACK → 进入 SYN_RCVD 状态
        //   4. 收到对方的 ACK → 进入 ESTABLISHED 状态
        //   5. 三次握手完成，函数返回
        cout << "[服务器] 正在监听端口 " << port << " ...\n";
        tcp_socket.listen_and_accept(tcp_config, adapter_config);
        cout << "[服务器] 客户端已连接！\n";

        // === 第四步：Echo 循环 —— 读取数据并原样返回 ===
        // 读取路径（五个模块协作）：
        //   网络 → UDP → TCPOverUDPSocketAdapter.read()
        //        → TCPConnection.segment_received()
        //          → TCPReceiver.segment_received()
        //            → StreamReassembler._handle_substring()  [重组乱序数据]
        //              → ByteStream.write()                   [写入有序字节流]
        //   应用层 ← tcp_socket.read()
        //          ← ByteStream.read()                        [从字节流读出]
        //
        // 写入路径（五个模块协作）：
        //   应用层 → tcp_socket.write()
        //          → TCPConnection.write()
        //            → ByteStream.write()                     [写入发送字节流]
        //            → TCPSender.fill_window()                [从字节流取数据，构造报文段]
        //              → TCPConnection.send_segment()         [附加 ACK/窗口信息]
        //                → TCPOverUDPSocketAdapter.write()     [封装成 UDP 发送]
        //   网络 ← UDP
        string buffer;
        size_t total_bytes = 0;

        while (!tcp_socket.eof()) {
            // 从自定义 TCP 连接中读取数据
            buffer = tcp_socket.read(4096);
            if (buffer.empty()) {
                continue;
            }

            total_bytes += buffer.size();
            cout << "[服务器] 收到 " << buffer.size() << " 字节: \"" << buffer << "\"\n";

            // 原样返回（echo）
            const size_t written = tcp_socket.write(buffer);
            cout << "[服务器] 回显 " << written << " 字节\n";
        }

        cout << "[服务器] 客户端断开连接，共传输 " << total_bytes << " 字节\n";

        // === 第五步：等待连接正常关闭 ===
        // 内部触发四次挥手：
        //   1. 对方发送 FIN → TCPReceiver 进入 FIN_RECV
        //   2. 我方发送 FIN → TCPSender 进入 FIN_SENT
        //   3. 收到 ACK → TCPSender 进入 FIN_ACKED
        //   4. clean_shutdown() 判断双方都完成 → 连接关闭
        tcp_socket.wait_until_closed();
        cout << "[服务器] 连接已正常关闭\n";

    } catch (const exception &e) {
        cerr << "[服务器] 异常: " << e.what() << endl;
        return EXIT_FAILURE;
    }

    return EXIT_SUCCESS;
}
