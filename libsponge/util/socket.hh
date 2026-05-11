#ifndef SPONGE_LIBSPONGE_SOCKET_HH
#define SPONGE_LIBSPONGE_SOCKET_HH

#include "address.hh"
#include "file_descriptor.hh"

#include <cstdint>
#include <functional>
#include <string>
#include <sys/socket.h>

// ============================================================================
// 类继承关系：
//
//   FileDescriptor          ← 引用计数的 fd 包装（shared_ptr 管理生命周期）
//       └── Socket          ← 所有网络 socket 的基类，封装通用 POSIX 调用
//             ├── UDPSocket         ← AF_INET + SOCK_DGRAM，用于 TCP-over-UDP
//             ├── TCPSocket         ← AF_INET + SOCK_STREAM，操作系统内核 TCP
//             └── LocalStreamSocket ← AF_UNIX + SOCK_STREAM，进程内管道通信
//
// 设计思路：
//   每种 socket 本质上都是一个内核文件描述符（int fd）。
//   FileDescriptor 用 shared_ptr 管理 fd 的生命周期，最后一个引用销毁时自动 close()。
//   Socket 在其上加一层，封装所有协议无关的操作（bind/connect/shutdown 等）。
//   各子类只需传入自己的 domain/type，无需重复实现这些操作。
// ============================================================================

//! \brief Base class for network sockets (TCP, UDP, etc.)
//! \details Socket is generally used via a subclass. See TCPSocket and UDPSocket for usage examples.
class Socket : public FileDescriptor {
  private:
    //! 内部辅助：getsockname / getpeername 的公共逻辑抽象
    //! 通过传入不同的系统调用函数指针，复用同一套地址读取代码
    Address get_address(const std::string &name_of_function,
                        const std::function<int(int, sockaddr *, socklen_t *)> &function) const;

  protected:
    //! 调用 socket(2) 系统调用创建一个新的内核 socket fd
    //! domain: AF_INET(IPv4) / AF_UNIX(本地)  type: SOCK_STREAM / SOCK_DGRAM
    Socket(const int domain, const int type);

    //! 从已有的 FileDescriptor 包装成 Socket（不创建新 fd，仅记录 domain/type 元信息）
    //! 用于 accept() 返回的连接、socketpair() 创建的一对 fd 等场景
    Socket(FileDescriptor &&fd, const int domain, const int type);

    //! 设置 socket 选项，封装 setsockopt(2)
    //! 模板参数使其可接受 int、struct timeval 等各种选项值类型
    template <typename option_type>
    void setsockopt(const int level, const int option, const option_type &option_value);

  public:
    //! 绑定本地地址，服务端监听前必须调用
    void bind(const Address &address);

    //! 连接到远端地址（对 UDP 来说是设置默认目标，并非真正握手）
    void connect(const Address &address);

    //! 关闭读/写方向，how: SHUT_RD / SHUT_WR / SHUT_RDWR
    void shutdown(const int how);

    //! 获取本端地址（getsockname）
    Address local_address() const;
    //! 获取对端地址（getpeername）
    Address peer_address() const;

    //! 设置 SO_REUSEADDR，使 TIME_WAIT 状态的端口可立即复用（服务端重启时常用）
    void set_reuseaddr();
};

// ============================================================================
// UDPSocket：无连接、面向数据报的 IPv4 socket
//
// 在本项目中的核心作用：
//   承载自定义 TCP 报文段（TCPSegment）。
//   TCPOverUDPSocketAdapter 接管 UDPSocket，
//   将 TCPSegment 序列化后作为 UDP payload 发送，
//   接收时从 UDP payload 反序列化出 TCPSegment 交给我们的 TCP 协议栈。
// ============================================================================
//! A wrapper around [UDP sockets](\ref man7::udp)
class UDPSocket : public Socket {
  protected:
    //! 从已有 fd 构造（供 TCPOverUDPSocketAdapter 内部使用，外部不直接调用）
    explicit UDPSocket(FileDescriptor &&fd) : Socket(std::move(fd), AF_INET, SOCK_DGRAM) {}

  public:
    //! 默认构造：创建一个未绑定、未连接的 UDP socket
    UDPSocket() : Socket(AF_INET, SOCK_DGRAM) {}

    //! recv() 的返回类型：同时携带数据内容和发送方地址
    //! （UDP 每次 recvfrom 都可能来自不同地址，因此必须随包返回源地址）
    struct received_datagram {
        Address source_address;  //!< 数据报的发送方地址（IP + 端口）
        std::string payload;     //!< UDP 载荷内容（本项目中为序列化后的 TCPSegment）
    };

    //! 接收一个数据报，返回载荷和发送方地址；mtu 限制单次最大读取字节数
    received_datagram recv(const size_t mtu = 65536);

    //! 同上，但由调用方提供存储空间以避免额外拷贝
    void recv(received_datagram &datagram, const size_t mtu = 65536);

    //! 向指定地址发送数据报（sendto，不需要提前 connect）
    void sendto(const Address &destination, const BufferViewList &payload);

    //! 向已 connect() 的默认目标地址发送数据报
    void send(const BufferViewList &payload);
};

//! \class UDPSocket
//! Functions in this class are essentially wrappers over their POSIX eponyms.
//!
//! Example:
//!
//! \include socket_example_1.cc

// ============================================================================
// TCPSocket：操作系统内核提供的 TCP socket
//
// 注意：这是内核的 TCP，与本项目自己实现的 TCPConnection 完全无关。
// 本项目中几乎不直接使用 TCPSocket，自定义 TCP 走的是 TCPOverUDPSpongeSocket。
// ============================================================================
//! A wrapper around [TCP sockets](\ref man7::tcp)
class TCPSocket : public Socket {
  private:
    //! 从已有 fd 构造，仅供 accept() 内部使用（新连接的 fd 由内核返回）
    explicit TCPSocket(FileDescriptor &&fd) : Socket(std::move(fd), AF_INET, SOCK_STREAM) {}

  public:
    //! 默认构造：创建一个未绑定、未连接的内核 TCP socket
    TCPSocket() : Socket(AF_INET, SOCK_STREAM) {}

    //! 开始监听，backlog 为半连接队列长度
    void listen(const int backlog = 16);

    //! 阻塞等待并接受一个新连接，返回代表该连接的新 TCPSocket
    TCPSocket accept();
};

//! \class TCPSocket
//! Functions in this class are essentially wrappers over their POSIX eponyms.
//!
//! Example:
//!
//! \include socket_example_2.cc

// ============================================================================
// LocalStreamSocket：AF_UNIX 域的流式 socket（本地进程间通信管道）
//
// 在本项目中的核心作用：
//   TCPSpongeSocket 通过 socketpair() 创建一对 LocalStreamSocket，
//   一端交给"应用线程"（用户的 read/write），
//   另一端交给"TCP 后台线程"（_thread_data），
//   两者通过这对管道传递数据，实现线程安全的数据交换。
//   这样应用线程永远不直接触碰 TCPConnection 的内部状态。
// ============================================================================
//! A wrapper around [Unix-domain stream sockets](\ref man7::unix)
class LocalStreamSocket : public Socket {
  public:
    //! 从已有 fd 构造（通常来自 socketpair()）
    explicit LocalStreamSocket(FileDescriptor &&fd) : Socket(std::move(fd), AF_UNIX, SOCK_STREAM) {}
};

//! \class LocalStreamSocket
//! Example:
//!
//! \include socket_example_3.cc

#endif  // SPONGE_LIBSPONGE_SOCKET_HH
