#include "tcp_header.hh"

#include <sstream>

using namespace std;

//! \param[in,out] p is a NetParser from which the TCP fields will be extracted
//! \returns a ParseResult indicating success or the reason for failure
//! \details It is important to check for (at least) the following potential errors
//!          (but note that NetParser inherently checks for certain errors;
//!          use that fact to your advantage!):
//!
//! - data stream inside the NetParser is too short to contain a header
//! - the header's `doff` field is shorter than the minimum allowed
//! - there is less data in the header than the `doff` field claims
//! - the checksum is bad
// 【parse()：字节流 → TCPHeader 结构体】
// NetParser 维护一个游标，每次 u8/u16/u32 调用都从当前位置读取并自动后移。
// 字段顺序必须与 RFC 793 TCP 头格式完全一致（见 tcp_header.hh 中的 ASCII 图）。
ParseResult TCPHeader::parse(NetParser &p) {
    sport = p.u16();                 // 源端口（2字节）
    dport = p.u16();                 // 目的端口（2字节）
    seqno = WrappingInt32{p.u32()};  // 序列号（4字节）
    ackno = WrappingInt32{p.u32()};  // 确认号（4字节）

    // doff 字段占该字节的高 4 位，低 4 位是 Reserved，右移 4 位取高4位
    // doff 单位是 32 位字（4字节），所以 TCP 头实际长度 = doff * 4 字节（最小 5*4=20）
    doff = p.u8() >> 4;

    // 标志位字节：6个标志位各占 1 bit，用位掩码提取
    // C++14 特性：二进制字面量（0b...）和数字分隔符（'）
    const uint8_t fl_b = p.u8();
    urg = static_cast<bool>(fl_b & 0b0010'0000);  // bit5: URG
    ack = static_cast<bool>(fl_b & 0b0001'0000);  // bit4: ACK
    psh = static_cast<bool>(fl_b & 0b0000'1000);  // bit3: PSH
    rst = static_cast<bool>(fl_b & 0b0000'0100);  // bit2: RST
    syn = static_cast<bool>(fl_b & 0b0000'0010);  // bit1: SYN
    fin = static_cast<bool>(fl_b & 0b0000'0001);  // bit0: FIN

    win   = p.u16();  // 窗口大小（2字节）
    cksum = p.u16();  // 校验和（2字节，已由 TCPSegment::parse 验证，这里只是读出来存着）
    uptr  = p.u16();  // 紧急指针（2字节，只有 URG=1 时有意义）

    if (doff < 5) {
        return ParseResult::HeaderTooShort;  // TCP 头最小 20 字节（doff 最小为 5）
    }

    // 跳过 TCP Options：doff*4 是实际头长度，减去固定头长度（20字节）= Options 字节数
    // 本实现不支持 TCP Options，直接跳过
    p.remove_prefix(doff * 4 - TCPHeader::LENGTH);

    if (p.error()) {
        return p.get_error();  // 传播 NetParser 在读取过程中记录的任何错误
    }

    return ParseResult::NoError;
}

// 【serialize()：TCPHeader 结构体 → 字节串】
// 与 parse() 完全对称，字段写入顺序与 RFC 793 格式一致。
// 注意：此函数不重新计算 cksum，调用方（TCPSegment::serialize）负责:
//   1. 先把 cksum 置 0
//   2. 调用此函数得到字节串
//   3. 对字节串计算 InternetChecksum
//   4. 把结果写回 cksum 字段，再调用一次此函数生成最终字节串
string TCPHeader::serialize() const {
    if (doff < 5) {
        throw runtime_error("TCP header too short");
    }

    string ret;
    ret.reserve(4 * doff);  // 预分配，避免多次扩容

    NetUnparser::u16(ret, sport);              // 源端口
    NetUnparser::u16(ret, dport);              // 目的端口
    NetUnparser::u32(ret, seqno.raw_value());  // 序列号（WrappingInt32 取原始 32 位值）
    NetUnparser::u32(ret, ackno.raw_value());  // 确认号

    // doff 存在高 4 位，低 4 位写 0（Reserved）
    NetUnparser::u8(ret, doff << 4);

    // 把 6 个 bool 标志位打包进一个字节
    const uint8_t fl_b = (urg ? 0b0010'0000 : 0) | (ack ? 0b0001'0000 : 0) | (psh ? 0b0000'1000 : 0) |
                         (rst ? 0b0000'0100 : 0) | (syn ? 0b0000'0010 : 0) | (fin ? 0b0000'0001 : 0);
    NetUnparser::u8(ret, fl_b);

    NetUnparser::u16(ret, win);    // 窗口大小
    NetUnparser::u16(ret, cksum);  // 校验和（由调用方填入）
    NetUnparser::u16(ret, uptr);   // 紧急指针

    // 如果有 Options（doff>5），resize 会在末尾补零字节占位
    ret.resize(4 * doff);

    return ret;
}

//! \returns A string with the header's contents
string TCPHeader::to_string() const {
    stringstream ss{};
    ss << hex << boolalpha << "TCP source port: " << +sport << '\n'
       << "TCP dest port: " << +dport << '\n'
       << "TCP seqno: " << seqno << '\n'
       << "TCP ackno: " << ackno << '\n'
       << "TCP doff: " << +doff << '\n'
       << "Flags: urg: " << urg << " ack: " << ack << " psh: " << psh << " rst: " << rst << " syn: " << syn
       << " fin: " << fin << '\n'
       << "TCP winsize: " << +win << '\n'
       << "TCP cksum: " << +cksum << '\n'
       << "TCP uptr: " << +uptr << '\n';
    return ss.str();
}

string TCPHeader::summary() const {
    stringstream ss{};
    ss << "Header(flags=" << (syn ? "S" : "") << (ack ? "A" : "") << (rst ? "R" : "") << (fin ? "F" : "")
       << ",seqno=" << seqno << ",ack=" << ackno << ",win=" << win << ")";
    return ss.str();
}

bool TCPHeader::operator==(const TCPHeader &other) const {
    // TODO(aozdemir) more complete check (right now we omit cksum, src, dst
    return seqno == other.seqno && ackno == other.ackno && doff == other.doff && urg == other.urg && ack == other.ack &&
           psh == other.psh && rst == other.rst && syn == other.syn && fin == other.fin && win == other.win &&
           uptr == other.uptr;
}
