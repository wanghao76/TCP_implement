#ifndef SPONGE_LIBSPONGE_TUNFD_ADAPTER_HH
#define SPONGE_LIBSPONGE_TUNFD_ADAPTER_HH

#include "tcp_over_ip.hh"
#include "tun.hh"

#include <optional>
#include <unordered_map>
#include <utility>

// ============================================================================
// TCPOverIPv4OverTunFdAdapter —— TUN 虚拟网卡传输路径适配器
//
// 【与 UDP 路径的对比】
//   UDP 路径：TCPSegment → UDP payload → OS UDP 栈 → 网络
//   TUN 路径：TCPSegment → IPv4 数据报（自己构造 IP 头） → TUN 设备 → OS 网络栈 → 网络
//
// 【TUN 设备是什么】
//   TUN（网络隧道）是 Linux 内核提供的虚拟网络设备。
//   对用户态程序来说，它就是一个普通的文件（/dev/net/tun），
//   write() 写入的字节会被内核当作"从网卡收到的 IP 数据报"处理，
//   read() 读出的字节是内核"要从该网卡发出的 IP 数据报"。
//   本项目通过 TUN 设备，让我们自己构造的 IPv4 数据报直接注入内核协议栈。
//
// 【CS144TCPSocket 使用的就是这条路径】
//   CS144TCPSocket 打开名为 "tun144" 的 TUN 设备（需提前用 ip tuntap add 创建），
//   这样我们的 TCP 可以与真实的远端主机通信。
//
// 【继承关系】
//   FdAdapterBase（配置 + listening 标志）
//       └── TCPOverIPv4Adapter（TCP ↔ IPv4 的封包/解包逻辑）
//             └── TCPOverIPv4OverTunFdAdapter（持有 TunFD，完成实际 I/O）
// ============================================================================

//! \brief A FD adapter for IPv4 datagrams read from and written to a TUN device
class TCPOverIPv4OverTunFdAdapter : public TCPOverIPv4Adapter {
  private:
    TunFD _tun;  //!< 底层 TUN 设备文件描述符（/dev/net/tun）

  public:
    //! 构造：接管 TunFD 所有权
    explicit TCPOverIPv4OverTunFdAdapter(TunFD &&tun) : _tun(std::move(tun)) {}

    //! 从 TUN 设备读一个 IPv4 数据报，解析出其中的 TCPSegment
    //! 流程：_tun.read() → 字节流 → IPv4Datagram::parse() → unwrap_tcp_in_ip() → TCPSegment
    std::optional<TCPSegment> read() {
        InternetDatagram ip_dgram;
        if (ip_dgram.parse(_tun.read()) != ParseResult::NoError) {
            return {};
        }
        return unwrap_tcp_in_ip(ip_dgram);
    }

    //! 将 TCPSegment 封装进 IPv4 数据报后写入 TUN 设备
    //! 流程：wrap_tcp_in_ip(seg) → InternetDatagram → serialize() → _tun.write()
    void write(TCPSegment &seg) { _tun.write(wrap_tcp_in_ip(seg).serialize()); }

    //! 隐式转换为 TunFD&，供 EventLoop 获取底层 fd 进行 poll
    operator TunFD &() { return _tun; }
    operator const TunFD &() const { return _tun; }
};

//! 在 TUN 适配器基础上包一层随机丢包，用于测试重传逻辑
using LossyTCPOverIPv4OverTunFdAdapter = LossyFdAdapter<TCPOverIPv4OverTunFdAdapter>;

#endif  // SPONGE_LIBSPONGE_TUNFD_ADAPTER_HH
