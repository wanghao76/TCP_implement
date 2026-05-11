#include "fd_adapter.hh"

#include <iostream>
#include <stdexcept>
#include <utility>

using namespace std;

// 【read()：从 UDP socket 收包，翻译为 TCPSegment】
// 返回 optional<TCPSegment>：空 = 包无效或与当前连接无关，调用方忽略即可
// 这是适配器的「收方向」，把底层网络字节流变成 TCPConnection 认识的对象
optional<TCPSegment> TCPOverUDPSocketAdapter::read() {
    // 从 UDP socket 阻塞接收一个完整数据报（含来源地址）
    auto datagram = _sock.recv();

    // 【过滤 1：地址过滤（连接已建立时）】
    // 连接建立后 listening()=false，只接受来自已知对端地址的包，
    // 其他地址的 UDP 包直接丢弃（可能是网络中的杂包）
    if (not listening() and (datagram.source_address != config().destination)) {
        return {};
    }

    // 【过滤 2：TCP 报文解析校验】
    // 把 UDP payload 当作 TCP 报文解析，伪首部种子传 0（UDP 路径不计算 IP 地址）
    // 解析失败（格式错误、校验和不对）则丢弃
    TCPSegment seg;
    if (ParseResult::NoError != seg.parse(move(datagram.payload), 0)) {
        return {};
    }

    // 【监听模式：服务端等待第一个 SYN】
    // listening()=true 时表示服务端还未建立连接，不知道客户端地址。
    // 收到第一个合法 SYN（且不是 RST）时：
    //   1. 把来源地址记为对端地址（之后只认这个客户端）
    //   2. 关闭监听模式，后续走「过滤 1」的地址匹配逻辑
    // 这就是 TCP 服务端「accept 连接」在 UDP 路径上的底层实现。
    if (listening()) {
        if (seg.header().syn and not seg.header().rst) {
            config_mutable().destination = datagram.source_address;  // 记住客户端地址
            set_listening(false);  // 连接确定，后续只认这个地址
        } else {
            return {};  // 监听阶段第一个包不是 SYN，拒绝
        }
    }

    return seg;  // 返回给上层 TCPConnection::segment_received()
}

// 【write()：把 TCPSegment 序列化后，作为 UDP payload 发出】
// 这是适配器的「发方向」，把 TCPConnection 生成的对象变成底层网络字节流
void TCPOverUDPSocketAdapter::write(TCPSegment &seg) {
    // 填写端口号（TCPConnection 生成 segment 时不填端口，由适配器负责）
    seg.header().sport = config().source.port();       // 本端端口
    seg.header().dport = config().destination.port();  // 对端端口
    // serialize(0)：伪首部种子为 0（UDP 路径），序列化为字节串后通过 UDP sendto 发出
    _sock.sendto(config().destination, seg.serialize(0));
}

// 显式实例化模板：把 LossyFdAdapter<TCPOverUDPSocketAdapter> 编译进当前翻译单元
// LossyFdAdapter 是在 TCPOverUDPSocketAdapter 外面再包一层「随机丢包」的测试用包装
template class LossyFdAdapter<TCPOverUDPSocketAdapter>;
