#ifndef SPONGE_LIBSPONGE_TCP_OVER_IP_HH
#define SPONGE_LIBSPONGE_TCP_OVER_IP_HH

#include "buffer.hh"
#include "fd_adapter.hh"
#include "ipv4_datagram.hh"
#include "tcp_segment.hh"

#include <optional>

// ============================================================================
// TCPOverIPv4Adapter —— TCP ↔ IPv4 的封包/解包逻辑（TUN 路径中间层）
//
// 【职责】
//   这个类只做一件事：在 TCPSegment 和 IPv4Datagram 之间互相转换。
//   它不持有任何 fd，也不直接执行 I/O，仅处理协议转换逻辑。
//   实际 I/O 由子类 TCPOverIPv4OverTunFdAdapter 通过 TunFD 完成。
//
// 【unwrap_tcp_in_ip —— 解包（接收方向）】
//   输入：InternetDatagram（已从 TunFD 读出并解析）
//   流程：
//     1. 检查 IP 目标地址是否是我们的地址（config().source）
//     2. 检查 IP 协议字段是否为 TCP（proto == 6）
//     3. 用 IPv4 伪首部校验和验证 TCP 校验和
//     4. 检查 TCP 目标端口是否是我们的端口
//     5. 监听模式下：记录第一个 SYN 的来源作为连接对端
//   输出：std::optional<TCPSegment>（过滤掉不属于本连接的包返回空）
//
// 【wrap_tcp_in_ip —— 封包（发送方向）】
//   输入：TCPSegment
//   流程：
//     1. 构造 IPv4Header（src/dst IP、TTL、proto=TCP）
//     2. 计算 IPv4 伪首部校验和，传给 TCPSegment.serialize() 计算 TCP 校验和
//     3. 将序列化后的 TCPSegment 作为 IPv4 载荷
//   输出：InternetDatagram（交给 TCPOverIPv4OverTunFdAdapter.write() 写入 TUN）
// ============================================================================

//! \brief A converter from TCP segments to serialized IPv4 datagrams
class TCPOverIPv4Adapter : public FdAdapterBase {
  public:
    //! 从 IPv4 数据报中解出 TCPSegment（含过滤和校验逻辑）
    std::optional<TCPSegment> unwrap_tcp_in_ip(const InternetDatagram &ip_dgram);

    //! 将 TCPSegment 封装进 IPv4 数据报（含 IP 头填写和校验和计算）
    InternetDatagram wrap_tcp_in_ip(TCPSegment &seg);
};

#endif  // SPONGE_LIBSPONGE_TCP_OVER_IP_HH
