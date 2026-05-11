#ifndef SPONGE_LIBSPONGE_FD_ADAPTER_HH
#define SPONGE_LIBSPONGE_FD_ADAPTER_HH

#include "file_descriptor.hh"
#include "lossy_fd_adapter.hh"
#include "socket.hh"
#include "tcp_config.hh"
#include "tcp_header.hh"
#include "tcp_segment.hh"

#include <optional>
#include <utility>

// ============================================================================
// 适配器层 —— TCPSegment 与底层传输 fd 之间的"翻译官"
//
// 【设计模式：适配器（Adapter）】
//   TCPConnection 只知道 TCPSegment（高层抽象），
//   底层可以是 UDP socket、TUN 设备等各种 fd，每种 fd 的读写格式不同。
//   适配器层屏蔽这种差异，让 TCPSpongeSocket 的事件循环只需调用统一的
//   adapter.read() / adapter.write(seg) 即可。
//
// 【类层次】
//   FdAdapterBase（配置 + listening 标志）
//       └── TCPOverUDPSocketAdapter   —— UDP 路径
//             └── LossyTCPOverUDPSocketAdapter（可模拟丢包）
//   （TUN 路径的 TCPOverIPv4Adapter 继承自 FdAdapterBase，在 tcp_over_ip.hh 中）
// ============================================================================

//! \brief Basic functionality for file descriptor adaptors
//! \details See TCPOverUDPSocketAdapter and TCPOverIPv4OverTunFdAdapter for more information.
class FdAdapterBase {
  private:
    FdAdapterConfig _cfg{};  //!< 连接配置（源/目标 IP:Port，丢包率等）
    bool _listen = false;    //!< 是否处于监听模式（服务端等待 SYN 时为 true）

  protected:
    FdAdapterConfig &config_mutable() { return _cfg; }

  public:
    //! 设置监听标志（服务端调用 listen_and_accept 时设为 true）
    void set_listening(const bool l) { _listen = l; }

    //! 查询是否处于监听模式
    bool listening() const { return _listen; }

    //! 获取当前配置（只读）
    const FdAdapterConfig &config() const { return _cfg; }

    //! 获取当前配置（可写，用于 connect/listen 时设置目标地址）
    FdAdapterConfig &config_mut() { return _cfg; }

    //! 时钟推进（UDP 路径无需处理，TUN 路径也不需要，留空接口保持一致）
    void tick(const size_t) {}
};

// ============================================================================
// TCPOverUDPSocketAdapter —— UDP 传输路径适配器
//
// 【工作原理】
//   发送：TCPSegment.serialize() → string → 作为 UDP payload → sendto()
//   接收：recvfrom() → UDP payload(string) → TCPSegment.parse() → 返回
//
// 【监听模式下的特殊行为（服务端）】
//   _listen = true 时，read() 接受来自任意地址的第一个 SYN 包，
//   记录其源地址为 config().destination，之后只处理来自该地址的包。
//   这模拟了 accept() 的行为。
//
// 【与 EventLoop 的接合】
//   TCPSpongeSocket 将 TCPOverUDPSocketAdapter 转型为 UDPSocket& 注册到 EventLoop，
//   poll(2) 监控 UDPSocket 的 fd 是否可读/可写。
// ============================================================================
//! \brief A FD adaptor that reads and writes TCP segments in UDP payloads
class TCPOverUDPSocketAdapter : public FdAdapterBase {
  private:
    UDPSocket _sock;  //!< 底层真实 UDP socket（持有所有权）

  public:
    //! 构造：接管 UDPSocket 所有权（move，避免 fd 重复 close）
    explicit TCPOverUDPSocketAdapter(UDPSocket &&sock) : _sock(std::move(sock)) {}

    //! 从 UDP payload 解析 TCPSegment；若包不属于本连接则返回空
    std::optional<TCPSegment> read();

    //! 将 TCPSegment 序列化后作为 UDP payload 发送给 config().destination
    void write(TCPSegment &seg);

    //! 隐式转换为 UDPSocket&，供 EventLoop 获取底层 fd 进行 poll
    operator UDPSocket &() { return _sock; }
    operator const UDPSocket &() const { return _sock; }
};

//! 在 TCPOverUDPSocketAdapter 基础上包一层随机丢包，用于测试重传逻辑
using LossyTCPOverUDPSocketAdapter = LossyFdAdapter<TCPOverUDPSocketAdapter>;

#endif  // SPONGE_LIBSPONGE_FD_ADAPTER_HH
