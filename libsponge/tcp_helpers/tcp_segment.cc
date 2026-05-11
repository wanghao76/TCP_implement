#include "tcp_segment.hh"

#include "parser.hh"
#include "util.hh"

#include <variant>

using namespace std;

// 【parse()：字节流 → TCPSegment 内存对象（反序列化）】
// 参数 datagram_layer_checksum：下层协议贡献的伪首部校验和种子
//   UDP 路径传 0（跳过伪首部），IPv4 路径传 pseudo_cksum()（包含 IP 地址信息）
ParseResult TCPSegment::parse(const Buffer buffer, const uint32_t datagram_layer_checksum) {
    // 第一步：校验和验证，覆盖「伪首部种子 + 整个 TCP 报文」
    // InternetChecksum 的性质：对正确数据求和结果为 0
    // 用种子初始化，再 add 整个 buffer（含 TCP 头 + TCP 数据）
    InternetChecksum check(datagram_layer_checksum);
    check.add(buffer);
    if (check.value()) {
        // 结果非零 → 数据损坏或伪首部不匹配，直接丢弃，不解析
        return ParseResult::BadChecksum;
    }

    // 第二步：校验和通过后，才真正解析字段
    // NetParser 是流式解析器，按顺序从 buffer 中读取字节
    NetParser p{buffer};
    _header.parse(p);        // 解析 TCP 头（20+ 字节）
    _payload = p.buffer();   // 剩余部分就是 TCP 数据（payload）
    return p.get_error();    // 返回解析过程中遇到的错误（截断等）
}

// 【length_in_sequence_space()：报文占用的序列号空间长度】
// TCP 序列号规则：payload 每字节占一个序列号，SYN 和 FIN 各额外占一个
// 这个值用于计算 ACK 号、窗口边界等
size_t TCPSegment::length_in_sequence_space() const {
    return payload().str().size() + (header().syn ? 1 : 0) + (header().fin ? 1 : 0);
}

// 【serialize()：TCPSegment 内存对象 → 字节流（序列化），交给下层发送】
// 参数 datagram_layer_checksum：与 parse() 含义相同，保持收发两端一致
BufferList TCPSegment::serialize(const uint32_t datagram_layer_checksum) const {
    TCPHeader header_out = _header;  // 拷贝一份，不修改原始 header
    header_out.cksum = 0;            // 计算校验和前必须先清零（校验和字段本身不能参与计算）

    // 计算校验和：覆盖「伪首部种子 + TCP 头（cksum=0）+ TCP 数据」
    InternetChecksum check(datagram_layer_checksum);
    check.add(header_out.serialize());  // TCP 头序列化为字节串
    check.add(_payload);                // TCP 数据
    header_out.cksum = check.value();   // 把结果写入头部的 cksum 字段

    // 组装最终输出：[TCP头字节串][TCP数据]
    // 返回 BufferList（零拷贝，不合并内存）
    BufferList ret;
    ret.append(header_out.serialize());
    ret.append(_payload);

    return ret;
}
