#ifndef SPONGE_LIBSPONGE_IPV4_DATAGRAM_HH
#define SPONGE_LIBSPONGE_IPV4_DATAGRAM_HH

#include "buffer.hh"
#include "ipv4_header.hh"

// ============================================================================
// IPv4Datagram —— IPv4 数据报的内存表示（TUN 路径专用）
//
// 【在协议栈中的位置】
//   TCPSegment
//       │  wrap_tcp_in_ip()  → 填写 IPv4 头（src IP、dst IP、proto=TCP、校验和等）
//       ▼
//   IPv4Datagram（= TCPSegment + IPv4Header）
//       │  serialize()       → 字节流
//       ▼
//   TunFD.write()            → 写入 /dev/net/tun → 内核路由转发
//
//   反向（接收）：
//   TunFD.read() → 字节流 → IPv4Datagram::parse() → unwrap_tcp_in_ip() → TCPSegment
//
// 【IPv4Header 做了什么】
//   - 填写版本（4）、IHL、TTL、协议号（6=TCP）、源/目标 IP
//   - 计算 IP 头校验和
//   - 计算 TCP 伪首部校验和（pseudo_cksum），传给 TCPSegment.parse()/serialize()
//     以便 TCP 层校验完整性
//
// 【UDP 路径不需要这一层】
//   UDP 路径中，IP 头由操作系统的 UDP/IP 栈自动添加，
//   我们的代码只看到 UDP payload，所以 TCPOverUDPSocketAdapter 不用 IPv4Datagram。
// ============================================================================

//! \brief [IPv4](\ref rfc::rfc791) Internet datagram
class IPv4Datagram {
  private:
    IPv4Header _header{};   //!< IP 头部（版本、TTL、协议、src/dst IP、校验和等）
    BufferList _payload{};  //!< IP 载荷（TCP 路径下即序列化后的 TCPSegment）

  public:
    //! 从字节流解析 IPv4 数据报（包括 IP 头 + 载荷）
    ParseResult parse(const Buffer buffer);

    //! 将 IPv4 数据报序列化为字节流（用于写入 TUN 设备）
    BufferList serialize() const;

    //! \name 字段访问器
    //!@{
    const IPv4Header &header() const { return _header; }
    IPv4Header &header() { return _header; }

    const BufferList &payload() const { return _payload; }
    BufferList &payload() { return _payload; }
    //!@}
};

//! 别名：在上下文中 "InternetDatagram" 语义更清晰
using InternetDatagram = IPv4Datagram;

#endif  // SPONGE_LIBSPONGE_IPV4_DATAGRAM_HH
