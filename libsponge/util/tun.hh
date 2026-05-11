#ifndef SPONGE_LIBSPONGE_TUN_HH
#define SPONGE_LIBSPONGE_TUN_HH

#include "file_descriptor.hh"

#include <string>

// ============================================================================
// TUN/TAP 设备 —— 用户态程序与内核网络栈之间的虚拟网卡
//
// 【什么是 TUN/TAP】
//   TUN/TAP 是 Linux 内核提供的虚拟网络设备驱动（内核文档见 tuntap.txt）。
//   - TUN（第三层，网络层）：收发 IPv4/IPv6 数据报（本项目使用）
//   - TAP（第二层，链路层）：收发以太网帧
//
// 【工作机制】
//   TUN 设备在用户态表现为一个文件 /dev/net/tun，
//   打开并配置后（ioctl TUNSETIFF），即可通过普通的 read/write 操作：
//   - write(ip_bytes)：内核将其视为"从该虚拟网卡收到了一个 IP 数据报"，
//                      经过内核路由、TCP/IP 栈等处理后转发
//   - read() → ip_bytes：内核将"要从该虚拟网卡发出去的 IP 数据报"交给用户态
//
// 【在本项目中的作用（TUN 路径）】
//   1. 系统管理员预先创建虚拟网卡：ip tuntap add mode tun user jason name tun144
//   2. CS144TCPSocket 在构造时打开 "tun144"
//   3. 我们构造好 IPv4 数据报（含自定义 TCP 报文段），write() 写入 TunFD
//   4. 内核收到这个 IP 包，按路由规则转发到真实网络
//   5. 回包到达时，内核将其从 tun144 "收到"，read() 可以拿到
//
// 【与 UDP 路径的区别】
//   UDP 路径：无需 root，IP 头由内核添加，不需要 TUN 设备
//   TUN 路径：需要预先创建 TUN 设备（通常需 root），IP 头由我们自己填写，
//             可以与真实主机（非本机上的进程）通信
// ============================================================================

//! A FileDescriptor to a [Linux TUN/TAP](https://www.kernel.org/doc/Documentation/networking/tuntap.txt) device
class TunTapFD : public FileDescriptor {
  public:
    //! 打开一个已存在的持久化 TUN 或 TAP 设备
    //! \param devname  设备名称，如 "tun144"（需提前用 ip tuntap add 创建）
    //! \param is_tun   true = TUN（IP 层），false = TAP（以太网层）
    //! 内部流程：open("/dev/net/tun") → ioctl(TUNSETIFF, devname) 绑定设备名
    explicit TunTapFD(const std::string &devname, const bool is_tun);
};

//! TUN 设备（第三层，收发 IPv4 数据报）
class TunFD : public TunTapFD {
  public:
    //! 打开名为 devname 的 TUN 设备（如 "tun144"）
    explicit TunFD(const std::string &devname) : TunTapFD(devname, true) {}
};

//! TAP 设备（第二层，收发以太网帧，本项目未使用）
class TapFD : public TunTapFD {
  public:
    //! 打开名为 devname 的 TAP 设备
    explicit TapFD(const std::string &devname) : TunTapFD(devname, false) {}
};

#endif  // SPONGE_LIBSPONGE_TUN_HH
