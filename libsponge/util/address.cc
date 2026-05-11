#include "address.hh"

#include "util.hh"

#include <array>
#include <arpa/inet.h>
#include <cstring>
#include <memory>
#include <netdb.h>
#include <stdexcept>
#include <system_error>

using namespace std;

// reinterpret_cast：把 sockaddr_storage * 强转为 sockaddr *
// 这是 POSIX 网络编程的标准用法，属于合法的 C 类型双关（type punning），
// 因为标准保证 sockaddr_storage 与 sockaddr 布局兼容（前几个字节是 ss_family）。
Address::Raw::operator sockaddr *() { return reinterpret_cast<sockaddr *>(&storage); }
Address::Raw::operator const sockaddr *() const { return reinterpret_cast<const sockaddr *>(&storage); }

// 从原始 sockaddr * 构造：接收系统调用（如 recvfrom）填充的地址
Address::Address(const sockaddr *addr, const size_t size) : _size(size) {
    // 防御性检查：传入的大小不能超过 sockaddr_storage 的容量
    if (size > sizeof(_address.storage)) {
        throw runtime_error("invalid sockaddr size");
    }
    // 按字节拷贝，不依赖具体类型（IPv4/IPv6 通用）
    memcpy(&_address.storage, addr, size);
}

// 【gai_error_category：让 getaddrinfo 融入 C++ 异常体系】
// 问题：getaddrinfo/getnameinfo 不用 errno，而是返回自己的错误码（EAI_NONAME 等），
//       需要 gai_strerror() 才能转成可读字符串。
// C++ <system_error> 机制要求提供一个 error_category 子类来描述这套错误码，
// 这样就能用统一的 tagged_error（继承自 system_error）抛出，
// 调用者 catch(system_error&) 就能拿到有意义的错误信息。
class gai_error_category : public error_category {
  public:
    const char *name() const noexcept override { return "gai_error_category"; }
    // gai_strerror() 是 getaddrinfo 错误码专用的 strerror，类似 strerror(errno)
    string message(const int return_value) const noexcept override { return gai_strerror(return_value); }
};

// 【核心构造函数：通过 getaddrinfo 解析地址】
// getaddrinfo 是现代 POSIX DNS 解析接口，同时支持主机名解析和数字地址解析。
// hints 控制行为：AI_NUMERICHOST = 不做 DNS，直接按数字解析；AI_ALL = 允许 DNS
Address::Address(const string &node, const string &service, const addrinfo &hints) : _size() {
    addrinfo *resolved_address = nullptr;

    // getaddrinfo 发起系统调用（可能触发 DNS 查询），成功后在堆上分配链表
    // 返回 0 表示成功，非 0 是 EAI_* 错误码
    const int gai_ret = getaddrinfo(node.c_str(), service.c_str(), &hints, &resolved_address);
    if (gai_ret != 0) {
        throw tagged_error(gai_error_category(), "getaddrinfo(" + node + ", " + service + ")", gai_ret);
    }

    if (resolved_address == nullptr) {
        throw runtime_error("getaddrinfo returned successfully but with no results");
    }

    // RAII：用 unique_ptr + 自定义 deleter 包住链表指针。
    // 这样即使后面的 Address(...) 构造函数抛异常，freeaddrinfo 也一定会被调用，
    // 不会泄漏 getaddrinfo 分配的堆内存。
    auto addrinfo_deleter = [](addrinfo *const x) { freeaddrinfo(x); };
    unique_ptr<addrinfo, decltype(addrinfo_deleter)> wrapped_address(resolved_address, move(addrinfo_deleter));

    // getaddrinfo 可能返回多个结果（如 IPv4+IPv6），这里只取第一个
    // 委托给 sockaddr * 构造函数完成实际的内存拷贝
    *this = Address(wrapped_address->ai_addr, wrapped_address->ai_addrlen);
}

//! \brief Build a `struct addrinfo` containing hints for [getaddrinfo(3)](\ref man3::getaddrinfo)
//! \param[in] ai_flags is the value of the `ai_flags` field in the [struct addrinfo](\ref man3::getaddrinfo)
//! \param[in] ai_family is the value of the `ai_family` field in the [struct addrinfo](\ref man3::getaddrinfo)
// 构造 getaddrinfo 的 hints 结构体（全零初始化后只设必要字段）
static inline addrinfo make_hints(const int ai_flags, const int ai_family) {
    addrinfo hints{};  // {} 零初始化，避免未定义字段影响行为
    hints.ai_flags = ai_flags;
    hints.ai_family = ai_family;
    return hints;
}

// 通过主机名+服务名构造：允许 DNS 解析（AI_ALL），只要 IPv4 结果（AF_INET）
// 例如：Address("google.com", "https") 会真正发起 DNS 查询
Address::Address(const string &hostname, const string &service)
    : Address(hostname, service, make_hints(AI_ALL, AF_INET)) {}

// 通过数字 IP + 端口号构造：不做 DNS（AI_NUMERICHOST | AI_NUMERICSERV）
// 例如：Address("8.8.8.8", 53) 直接解析字符串，不查 /etc/hosts 也不发网络请求
Address::Address(const string &ip, const uint16_t port)
    : Address(ip, ::to_string(port), make_hints(AI_NUMERICHOST | AI_NUMERICSERV, AF_INET)) {}

// 【ip_port()：二进制地址 → 人类可读字符串】
// getnameinfo 是 getaddrinfo 的逆操作：把 sockaddr 转回字符串。
// NI_NUMERICHOST：不做反向 DNS（PTR 查询），直接输出点分十进制如 "8.8.8.8"
// NI_NUMERICSERV：不查 /etc/services，直接输出数字端口如 "53"
// NI_MAXHOST / NI_MAXSERV 是标准定义的最大长度常量，用 array 在栈上分配，避免动态内存。
pair<string, uint16_t> Address::ip_port() const {
    array<char, NI_MAXHOST> ip{};
    array<char, NI_MAXSERV> port{};

    const int gni_ret =
        getnameinfo(_address, _size, ip.data(), ip.size(), port.data(), port.size(), NI_NUMERICHOST | NI_NUMERICSERV);
    if (gni_ret != 0) {
        throw tagged_error(gai_error_category(), "getnameinfo", gni_ret);
    }

    return {ip.data(), stoi(port.data())};
}

string Address::to_string() const {
    const auto ip_and_port = ip_port();
    return ip_and_port.first + ":" + ::to_string(ip_and_port.second);
}

// 【ipv4_numeric()：提取 32 位整数 IP（主机字节序）】
// 用途：计算 TCP 伪首部校验和时需要把 IP 地址当整数参与运算（见 IPv4Header::pseudo_cksum()）
// 字节序：网络传输用大端（big-endian），x86 CPU 用小端（little-endian）
//         be32toh = big-endian 32-bit to host byte order
uint32_t Address::ipv4_numeric() const {
    if (_address.storage.ss_family != AF_INET or _size != sizeof(sockaddr_in)) {
        throw runtime_error("ipv4_numeric called on non-IPV4 address");
    }

    // 从 sockaddr_storage 里取出 sockaddr_in（包含 sin_addr.s_addr = 网络字节序 IP）
    sockaddr_in ipv4_addr{};
    memcpy(&ipv4_addr, &_address.storage, _size);

    // 网络字节序（大端）→ 主机字节序（小端 x86）
    return be32toh(ipv4_addr.sin_addr.s_addr);
}

// 【from_ipv4_numeric()：32 位整数 IP → Address】
// 与 ipv4_numeric() 互逆。htobe32 = host to big-endian 32-bit
Address Address::from_ipv4_numeric(const uint32_t ip_address) {
    sockaddr_in ipv4_addr{};
    ipv4_addr.sin_family = AF_INET;
    ipv4_addr.sin_addr.s_addr = htobe32(ip_address);  // 主机字节序 → 网络字节序

    return {reinterpret_cast<sockaddr *>(&ipv4_addr), sizeof(ipv4_addr)};
}

// equality
bool Address::operator==(const Address &other) const {
    if (_size != other._size) {
        return false;
    }

    return 0 == memcmp(&_address, &other._address, _size);
}
