#include "tcp_over_ip.hh"

#include "ipv4_datagram.hh"
#include "ipv4_header.hh"
#include "parser.hh"

#include <arpa/inet.h>
#include <stdexcept>
#include <unistd.h>
#include <utility>

using namespace std;

// 【unwrap_tcp_in_ip：IPv4 数据报 → TCPSegment（接收方向）】
//
// 这是 TUN 路径的「收包解包」核心逻辑。
// 从 TunFD 读出的原始字节是完整的 IPv4 数据报（含 IP 头 + TCP 头 + TCP 数据），
// 本函数负责层层过滤和解析，最终返回属于本连接的 TCPSegment。
//
// 过滤顺序（逐步缩小范围，失败立即返回空）：
//   1. IP 目标地址是否是我们的地址
//   2. IP 源地址是否是已知对端地址（连接已建立时）
//   3. IP 协议号是否为 TCP（proto == 6）
//   4. TCP 校验和验证（伪首部用真实 IP 地址计算）
//   5. TCP 目标端口是否是我们的端口
//   6. 监听模式：第一个 SYN → 记录对端地址和端口
//   7. TCP 源端口是否是已知对端端口（连接已建立时）
optional<TCPSegment> TCPOverIPv4Adapter::unwrap_tcp_in_ip(const InternetDatagram &ip_dgram) {
    // 【过滤1】IP 目标地址必须是本端地址
    // 注：绑定 INADDR_ANY(0) 时允许任意目标地址（只在监听模式下会发生）
    if (not listening() and (ip_dgram.header().dst != config().source.ipv4_numeric())) {
        return {};
    }

    // 【过滤2】IP 源地址必须是已知对端（连接建立后才启用，监听时跳过）
    if (not listening() and (ip_dgram.header().src != config().destination.ipv4_numeric())) {
        return {};
    }

    // 【过滤3】IP 协议字段必须是 TCP（6）
    // TUN 设备可能收到 ICMP、UDP 等其他协议的包，全部丢弃
    if (ip_dgram.header().proto != IPv4Header::PROTO_TCP) {
        return {};
    }

    // 【过滤4】解析并校验 TCP 报文
    // 注意：这里传入 ip_dgram.header().pseudo_cksum()
    // 伪首部包含 src/dst IP + 协议号 + TCP 段长度，满足 RFC 793 要求
    // 与 UDP 路径传 0 不同，TUN 路径有真实 IP 头，必须用真实伪首部校验
    TCPSegment tcp_seg;
    if (ParseResult::NoError != tcp_seg.parse(ip_dgram.payload(), ip_dgram.header().pseudo_cksum())) {
        return {};
    }

    // 【过滤5】TCP 目标端口必须是本端端口
    // IP 层只过滤地址，TCP 端口在这里才过滤
    if (tcp_seg.header().dport != config().source.port()) {
        return {};
    }

    // 【监听模式：服务端等待第一个 SYN】
    // listening()=true 时服务端还不知道客户端地址/端口，接受任意来源的 SYN。
    // 收到合法 SYN 后：
    //   - config().source：更新为数据报目标 IP（即本端真实地址，而非 INADDR_ANY）
    //   - config().destination：记录客户端 IP + TCP 源端口
    // 之后的过滤1/2/7 就能精确匹配这个连接的所有后续报文。
    if (listening()) {
        if (tcp_seg.header().syn and not tcp_seg.header().rst) {
            // inet_ntoa + htobe32：将 32 位主机序 IP 转为点分十进制字符串
            config_mutable().source = {inet_ntoa({htobe32(ip_dgram.header().dst)}), config().source.port()};
            config_mutable().destination = {inet_ntoa({htobe32(ip_dgram.header().src)}), tcp_seg.header().sport};
            set_listening(false);
        } else {
            return {};  // 监听阶段收到非 SYN，拒绝
        }
    }

    // 【过滤7】TCP 源端口必须是已知对端端口（监听模式结束后才生效）
    if (tcp_seg.header().sport != config().destination.port()) {
        return {};
    }

    return tcp_seg;
}

// 【wrap_tcp_in_ip：TCPSegment → IPv4 数据报（发送方向）】
//
// 这是 TUN 路径的「发包封包」核心逻辑。
// 把 TCPConnection 生成的 TCPSegment 封装进完整的 IPv4 数据报，
// 交给 TCPOverIPv4OverTunFdAdapter.write() 写入 TUN 设备，
// 内核收到后按路由规则从真实网卡发出。
InternetDatagram TCPOverIPv4Adapter::wrap_tcp_in_ip(TCPSegment &seg) {
    // 填写 TCP 端口号（TCPConnection 不填端口，由适配器负责）
    seg.header().sport = config().source.port();
    seg.header().dport = config().destination.port();

    // 构造 IPv4 数据报，填写 IP 头
    InternetDatagram ip_dgram;
    ip_dgram.header().src = config().source.ipv4_numeric();       // 源 IP（主机字节序整数）
    ip_dgram.header().dst = config().destination.ipv4_numeric();  // 目的 IP
    // IP 总长度 = IP 头长度 + TCP 头长度 + TCP 数据长度
    // hlen 单位是 32 位字，doff 单位也是 32 位字，payload().size() 是字节数
    ip_dgram.header().len = ip_dgram.header().hlen * 4 + seg.header().doff * 4 + seg.payload().size();

    // 序列化 TCP 报文，校验和种子用 IPv4 伪首部（包含真实 IP 地址）
    // 这是 TUN 路径与 UDP 路径最关键的区别：
    //   UDP 路径：seg.serialize(0)            ← 伪首部全零
    //   TUN 路径：seg.serialize(pseudo_cksum) ← 真实 IP 地址参与校验
    ip_dgram.payload() = seg.serialize(ip_dgram.header().pseudo_cksum());

    // 返回完整的 IPv4 数据报（IP 头的 checksum 由 InternetDatagram::serialize() 计算）
    return ip_dgram;
}
