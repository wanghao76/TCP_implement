// ============================================================================
// TCP 协议栈完整演示 —— 同进程回环通信（Loopback Demo）
//
// 这个程序在同一个进程中创建两个 TCPConnection（客户端和服务器），
// 直接交换 TCPSegment，完整演示五个模块的协作过程。
//
// 优势：
//   1. 不需要 sudo、TUN 设备、网络配置
//   2. 可以清晰看到每一步的状态变化
//   3. 完整覆盖 TCP 的生命周期：握手 → 数据传输 → 挥手
//
// 数据流路径（以客户端发送 "Hello" 为例）：
//
//   客户端进程：
//     client.write("Hello")
//       → ByteStream(outbound).write("Hello")
//       → TCPSender.fill_window()  构造报文段 [seqno=X, payload="Hello"]
//       → TCPConnection.send_segment()  附加 ACK: [ackno=Y, win=65535]
//       → client.segments_out()  报文段进入发送队列
//
//   手动搬运报文段（模拟网络传输）：
//     seg = client.segments_out().front()
//     server.segment_received(seg)
//
//   服务器进程：
//     TCPConnection.segment_received(seg)
//       → TCPReceiver.segment_received(seg)
//         → WrappingInt32 → 转换 seqno 为 stream_index
//         → StreamReassembler._handle_substring("Hello", index)
//           → 重组（本例中顺序到达，直接写入）
//           → ByteStream(inbound).write("Hello")
//       → TCPSender.ack_received(ackno, win)  更新发送窗口
//     server.inbound_stream().read(5)  → "Hello"
// ============================================================================

#include "tcp_connection.hh"
#include "tcp_config.hh"
#include "tcp_state.hh"

#include <iostream>
#include <string>
#include <vector>
#include <cassert>

using namespace std;

// 辅助函数：把一端输出的报文段送到另一端（模拟网络传输）
static void transfer_segments(TCPConnection &from, TCPConnection &to, const string &direction) {
    size_t count = 0;
    while (!from.segments_out().empty()) {
        TCPSegment seg = move(from.segments_out().front());
        from.segments_out().pop();

        // 打印报文段信息
        cout << "  " << direction << " [";
        if (seg.header().syn) cout << "SYN ";
        if (seg.header().ack) cout << "ACK ";
        if (seg.header().fin) cout << "FIN ";
        if (seg.header().rst) cout << "RST ";
        cout << "seq=" << seg.header().seqno
             << " ack=" << seg.header().ackno
             << " win=" << seg.header().win
             << " payload=" << seg.payload().size() << "B";
        cout << "]\n";

        to.segment_received(seg);
        count++;
    }
}

// 辅助函数：打印连接状态
static void print_state(const string &name, TCPConnection &conn) {
    cout << "  [" << name << "] 状态: " << conn.state().name()
         << " | 在途: " << conn.bytes_in_flight() << "B"
         << " | 未重组: " << conn.unassembled_bytes() << "B"
         << " | 活跃: " << (conn.active() ? "是" : "否") << "\n";
}

int main() {
    try {
        cout << "================================================================\n";
        cout << "  TCP 协议栈完整演示 —— 五模块协作过程\n";
        cout << "================================================================\n\n";

        // === 创建两个 TCPConnection ===
        TCPConfig config;
        config.recv_capacity = 65535;
        config.send_capacity = 65535;

        TCPConnection client{config};
        TCPConnection server{config};

        // ============================================================
        // 第一阶段：TCP 三次握手（Three-Way Handshake）
        // ============================================================
        cout << "【阶段一】三次握手 —— 建立连接\n";
        cout << "────────────────────────────────\n";

        // 第一次握手：客户端 → 服务器 (SYN)
        // 客户端调用 connect()：
        //   → TCPSender.fill_window() 在 CLOSED 状态下发送 SYN
        //   → 进入 SYN_SENT 状态
        cout << "\n1. 客户端发起连接 (connect)\n";
        client.connect();
        print_state("客户端", client);
        print_state("服务器", server);

        cout << "\n   客户端 ──SYN──→ 服务器:\n";
        transfer_segments(client, server, "客户端→服务器");
        print_state("客户端", client);
        print_state("服务器", server);

        // 第二次握手：服务器 → 客户端 (SYN+ACK)
        // 服务器收到 SYN：
        //   → segment_received() → TCPReceiver 进入 SYN_RECV
        //   → 检测到被动打开 → connect() → TCPSender 发送 SYN
        //   → send_segment() 附加 ACK 信息 → SYN+ACK
        cout << "\n2. 服务器回复 (SYN+ACK)\n";
        cout << "   服务器 ──SYN+ACK──→ 客户端:\n";
        transfer_segments(server, client, "服务器→客户端");
        print_state("客户端", client);
        print_state("服务器", server);

        // 第三次握手：客户端 → 服务器 (ACK)
        // 客户端收到 SYN+ACK：
        //   → TCPReceiver 进入 SYN_RECV
        //   → TCPSender.ack_received() → SYN 被确认 → SYN_ACKED
        //   → 进入 ESTABLISHED 状态
        cout << "\n3. 客户端确认 (ACK)\n";
        cout << "   客户端 ──ACK──→ 服务器:\n";
        transfer_segments(client, server, "客户端→服务器");
        print_state("客户端", client);
        print_state("服务器", server);

        cout << "\n✓ 三次握手完成！双方进入 ESTABLISHED 状态\n";

        // ============================================================
        // 第二阶段：数据传输
        // ============================================================
        cout << "\n\n【阶段二】数据传输 —— 客户端发送，服务器回显\n";
        cout << "────────────────────────────────────────────\n";

        // 客户端发送 "Hello, TCP!"
        const string message1 = "Hello, TCP!";
        cout << "\n1. 客户端写入: \"" << message1 << "\"\n";

        // 数据流经：
        //   client.write("Hello, TCP!")
        //     → ByteStream(outbound).write("Hello, TCP!")   [写入11字节]
        //     → TCPSender.fill_window()                      [构造报文段]
        //       → 从 ByteStream 读取数据
        //       → 创建 TCPSegment: seqno=ISN+1, payload="Hello, TCP!"
        //     → TCPConnection.send_segment()                 [附加 ACK 信息]
        //       → seg.header().ack = true
        //       → seg.header().ackno = Receiver 的确认号
        //       → seg.header().win = Receiver 的窗口大小
        //     → 放入 segments_out()
        size_t written = client.write(message1);
        cout << "   实际写入: " << written << " 字节\n";
        cout << "   在途字节: " << client.bytes_in_flight() << "\n";

        cout << "\n   客户端 ──DATA──→ 服务器:\n";
        transfer_segments(client, server, "客户端→服务器");

        // 服务器端读取数据
        // 数据流经：
        //   server.segment_received(seg)
        //     → TCPReceiver.segment_received(seg)
        //       → unwrap(seqno, ISN, checkpoint) → absolute_seqno
        //       → stream_index = absolute_seqno - 1 (减去 SYN)
        //       → StreamReassembler.push_substring("Hello, TCP!", stream_index, false)
        //         → _handle_substring()  [处理重叠、排序]
        //         → ByteStream(inbound).write("Hello, TCP!")  [顺序数据直接写入]
        //     → TCPSender.ack_received(ackno, win)  [更新窗口]
        //     → send_empty_segment() 或 fill_window() [可能发送 ACK]
        string received = server.inbound_stream().read(message1.size());
        cout << "\n   服务器读取: \"" << received << "\"\n";
        assert(received == message1);
        cout << "   ✓ 数据正确！\n";

        // 服务器 ACK → 客户端
        cout << "\n   服务器 ──ACK──→ 客户端:\n";
        transfer_segments(server, client, "服务器→客户端");
        cout << "   客户端在途字节: " << client.bytes_in_flight() << " (应为0，数据已确认)\n";

        // 服务器回显
        cout << "\n2. 服务器回显: \"" << received << "\"\n";
        server.write(received);
        cout << "   服务器 ──DATA──→ 客户端:\n";
        transfer_segments(server, client, "服务器→客户端");

        string echo = client.inbound_stream().read(received.size());
        cout << "   客户端读取回显: \"" << echo << "\"\n";
        assert(echo == message1);
        cout << "   ✓ 回显正确！\n";

        // 客户端 ACK → 服务器
        cout << "\n   客户端 ──ACK──→ 服务器:\n";
        transfer_segments(client, server, "客户端→服务器");

        // 再发一条更长的消息
        const string message2 = "This is a test of our custom TCP protocol stack with ByteStream, StreamReassembler, TCPReceiver, TCPSender, and TCPConnection modules!";
        cout << "\n3. 客户端写入长消息 (" << message2.size() << " 字节)\n";
        written = client.write(message2);
        cout << "   实际写入: " << written << " 字节\n";
        cout << "   客户端 ──DATA──→ 服务器:\n";
        transfer_segments(client, server, "客户端→服务器");

        received = server.inbound_stream().read(message2.size());
        cout << "   服务器读取: \"" << received << "\"\n";
        assert(received == message2);
        cout << "   ✓ 长消息传输正确！\n";

        cout << "\n   服务器 ──ACK──→ 客户端:\n";
        transfer_segments(server, client, "服务器→客户端");

        // ============================================================
        // 第三阶段：TCP 四次挥手（Connection Teardown）
        // ============================================================
        cout << "\n\n【阶段三】四次挥手 —— 关闭连接\n";
        cout << "────────────────────────────────\n";

        // 客户端先关闭（主动关闭方）
        // client.end_input_stream()
        //   → ByteStream(outbound).end_input()  [标记流结束]
        //   → TCPSender.fill_window()            [构造带 FIN 的报文段]
        //   → TCPConnection.send_segment()       [附加 ACK 信息]
        cout << "\n1. 客户端关闭写入端 (end_input_stream)\n";
        client.end_input_stream();
        print_state("客户端", client);

        cout << "\n   客户端 ──FIN──→ 服务器:\n";
        transfer_segments(client, server, "客户端→服务器");
        print_state("客户端", client);
        print_state("服务器", server);

        // 服务器回复 ACK
        cout << "\n2. 服务器确认 FIN\n";
        cout << "   服务器 ──ACK──→ 客户端:\n";
        transfer_segments(server, client, "服务器→客户端");
        print_state("客户端", client);
        print_state("服务器", server);

        // 服务器也关闭
        cout << "\n3. 服务器也关闭写入端 (end_input_stream)\n";
        server.end_input_stream();
        cout << "   服务器 ──FIN──→ 客户端:\n";
        transfer_segments(server, client, "服务器→客户端");
        print_state("客户端", client);
        print_state("服务器", server);

        // 客户端回复最后的 ACK
        cout << "\n4. 客户端确认服务器的 FIN\n";
        cout << "   客户端 ──ACK──→ 服务器:\n";
        transfer_segments(client, server, "客户端→服务器");
        print_state("客户端", client);
        print_state("服务器", server);

        // TIME_WAIT 阶段
        cout << "\n5. TIME_WAIT 阶段\n";
        cout << "   客户端是主动关闭方，需要等待 10 * rt_timeout 毫秒\n";
        cout << "   （防止最后的 ACK 丢失，对方重传 FIN 时还能回复）\n";
        cout << "   当前 rt_timeout = " << config.rt_timeout << "ms, 需等待 "
             << 10 * config.rt_timeout << "ms\n";
        print_state("客户端", client);
        print_state("服务器", server);

        // 模拟时间流逝，让 TIME_WAIT 到期
        cout << "\n   模拟时间流逝 " << 10 * config.rt_timeout << "ms...\n";
        client.tick(10 * config.rt_timeout);
        print_state("客户端", client);
        print_state("服务器", server);

        cout << "\n✓ 四次挥手完成！连接已正常关闭\n";

        // ============================================================
        // 总结
        // ============================================================
        cout << "\n\n================================================================\n";
        cout << "  演示完毕！以上过程完整展示了五个模块的协作：\n";
        cout << "  \n";
        cout << "  ByteStream        ← 有序字节流（读写缓冲区）\n";
        cout << "  StreamReassembler ← 乱序数据重组\n";
        cout << "  TCPReceiver       ← 接收报文段、序列号转换、驱动重组\n";
        cout << "  TCPSender         ← 构造报文段、填充窗口、超时重传\n";
        cout << "  TCPConnection     ← 总调度：协调收发、管理生命周期\n";
        cout << "================================================================\n";

        return EXIT_SUCCESS;

    } catch (const exception &e) {
        cerr << "异常: " << e.what() << endl;
        return EXIT_FAILURE;
    }
}
