#ifndef SPONGE_LIBSPONGE_ADDRESS_HH
#define SPONGE_LIBSPONGE_ADDRESS_HH

#include <cstddef>
#include <cstdint>
#include <netdb.h>
#include <netinet/in.h>
#include <string>
#include <sys/socket.h>
#include <utility>

// 【Address 类整体设计】
// POSIX 网络 API 存在历史遗留的类型混乱：
//   真实地址类型：sockaddr_in（IPv4, 16字节）、sockaddr_in6（IPv6, 28字节）...
//   系统调用接口：connect/bind/sendto 统一只接受 sockaddr * 指针
// 应对方式：用 sockaddr_storage（足够大、对齐正确的 union）存储任意地址，
//           用 reinterpret_cast 在需要时转成 sockaddr *。
// Address 类将这套复杂的 C 风格用法封装成干净的 C++ 接口。

//! Wrapper around [IPv4 addresses](@ref man7::ip) and DNS operations.
class Address {
  public:
    //! \brief Wrapper around [sockaddr_storage](@ref man7::socket).
    //! \details A `sockaddr_storage` is enough space to store any socket address (IPv4 or IPv6).
    // 【Raw 内嵌类】
    // 作用：把 sockaddr_storage 包一层，提供隐式转换运算符，
    //       让它可以直接当 sockaddr * 传给系统调用（connect/bind 等）。
    // 为什么不直接用 sockaddr_storage？因为系统调用要的是指针，
    // 而直接 &storage 需要 reinterpret_cast，封装在这里避免到处强转。
    class Raw {
      public:
        sockaddr_storage storage{};  //!< 实际存储空间，足以容纳任何地址类型
        operator sockaddr *();             // 隐式转换：传给 connect/bind 等写操作
        operator const sockaddr *() const; // 隐式转换：传给 getnameinfo 等读操作
    };

  private:
    socklen_t _size;  //!< 实际地址的字节数（IPv4=sizeof(sockaddr_in)=16）
    Raw _address{};   //!< 存储地址的 sockaddr_storage 包装

    //! 私有：通过 getaddrinfo hints 构造（DNS解析的核心路径）
    Address(const std::string &node, const std::string &service, const addrinfo &hints);

  public:
    //! 通过主机名+服务名构造，内部调用 getaddrinfo 做 DNS 解析
    //! 例如：Address("google.com", "https")
    Address(const std::string &hostname, const std::string &service);

    //! 通过点分十进制 IP + 端口号构造，不做 DNS 解析
    //! 例如：Address("8.8.8.8", 53)
    Address(const std::string &ip, const std::uint16_t port = 0);

    //! 从原始 sockaddr * 构造（接收 recvfrom 等系统调用返回的地址时使用）
    Address(const sockaddr *addr, const std::size_t size);

    //! Equality comparison.
    bool operator==(const Address &other) const;
    bool operator!=(const Address &other) const { return not operator==(other); }

    //! \name Conversions
    //!@{

    //! 返回点分十进制 IP 字符串和端口号，内部调用 getnameinfo
    std::pair<std::string, uint16_t> ip_port() const;
    //! 只取 IP 字符串（"18.243.0.1"）
    std::string ip() const { return ip_port().first; }
    //! 只取端口号（主机字节序）
    uint16_t port() const { return ip_port().second; }
    //! 取 32 位整数形式的 IPv4 地址（主机字节序，便于计算伪首部校验和）
    uint32_t ipv4_numeric() const;
    //! 从 32 位整数（主机字节序）构造 Address
    static Address from_ipv4_numeric(const uint32_t ip_address);
    //! 人类可读字符串，如 "8.8.8.8:53"
    std::string to_string() const;
    //!@}

    //! \name Low-level operations
    //!@{

    //! 地址的字节长度，传给 connect/bind 时需要
    socklen_t size() const { return _size; }
    //! 隐式转换为 const sockaddr *，让 Address 可以直接传给系统调用
    //! 例如：connect(fd, address, address.size())  ← address 在这里触发此转换
    operator const sockaddr *() const { return _address; }
    //!@}
};

//! \class Address
//! For example, you can do DNS lookups:
//!
//! \include address_example_1.cc
//!
//! or you can specify an IP address and port number:
//!
//! \include address_example_2.cc
//!
//! Once you have an address, you can convert it to other useful representations, e.g.,
//!
//! \include address_example_3.cc

#endif  // SPONGE_LIBSPONGE_ADDRESS_HH
