#ifndef SPONGE_LIBSPONGE_TCP_SEGMENT_HH
#define SPONGE_LIBSPONGE_TCP_SEGMENT_HH

#include "buffer.hh"
#include "tcp_header.hh"

#include <cstdint>

// ============================================================================
// TCPSegment —— TCP 报文段的完整表示（内存格式，非线上格式）
//
// 【在协议栈中的位置】
//   TCPConnection 生成/消费 TCPSegment：
//   - 发送方向：TCPSender 填写字段 → TCPConnection 放入 segments_out 队列
//               → 适配器调用 seg.serialize() → 变成字节流 → 发到网络
//   - 接收方向：字节流从网络到来 → 适配器调用 seg.parse() → 还原为 TCPSegment
//               → TCPConnection::segment_received() 处理
//
// 【TCPSegment = TCPHeader + payload】
//   TCPHeader：20字节固定头部，含 SYN/FIN/ACK 标志、seqno、ackno、窗口等
//   payload  ：承载应用数据，用 Buffer（零拷贝引用计数）存储
//
// 【checksum 计算】
//   TCP 的校验和覆盖"伪首部 + TCP头 + 数据"，伪首部由 IP 层提供（src IP、dst IP、协议号、长度）
//   - UDP 路径：伪首部校验和为 0（忽略）
//   - TUN 路径：IPv4Header::pseudo_cksum() 计算伪首部，传入 parse()/serialize()
// ============================================================================

//! \brief [TCP](\ref rfc::rfc793) segment
class TCPSegment {
  private:
    TCPHeader _header{};  //!< 20 字节 TCP 头部（见 tcp_header.hh）
    Buffer _payload{};    //!< 应用数据载荷（零拷贝 Buffer，避免不必要的内存拷贝）

  public:
    //! 从字节流解析 TCP 报文段（网络 → 内存）
    //! \param buffer                  待解析的原始字节
    //! \param datagram_layer_checksum IPv4 伪首部校验和（UDP 路径传 0）
    ParseResult parse(const Buffer buffer, const uint32_t datagram_layer_checksum = 0);

    //! 将 TCP 报文段序列化为字节流（内存 → 网络）
    //! \param datagram_layer_checksum IPv4 伪首部校验和（UDP 路径传 0）
    BufferList serialize(const uint32_t datagram_layer_checksum = 0) const;

    //! \name 字段访问器
    //!@{
    const TCPHeader &header() const { return _header; }
    TCPHeader &header() { return _header; }

    const Buffer &payload() const { return _payload; }
    Buffer &payload() { return _payload; }
    //!@}

    //! 报文段在序列号空间中占用的长度
    //! = payload 字节数 + (SYN ? 1 : 0) + (FIN ? 1 : 0)
    //! SYN 和 FIN 各消耗一个序列号，但不携带实际数据字节
    size_t length_in_sequence_space() const;
};

#endif  // SPONGE_LIBSPONGE_TCP_SEGMENT_HH
