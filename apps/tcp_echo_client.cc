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
            // 数据流经：ByteStream → TCPSender → TCPConnection → UDP → 网络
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
