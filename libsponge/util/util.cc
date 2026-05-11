#include "util.hh"

#include <array>
#include <cctype>
#include <chrono>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <sys/socket.h>

using namespace std;

//! \returns the number of milliseconds since the program started
uint64_t timestamp_ms() {
    using time_point = std::chrono::steady_clock::time_point;
    // static：只在第一次调用时初始化，之后每次调用复用同一个起始时刻
    // steady_clock：单调时钟，不受系统时间调整影响，适合测量时间间隔
    static const time_point program_start = std::chrono::steady_clock::now();
    const time_point now = std::chrono::steady_clock::now();
    // 返回从"程序启动"到"现在"的毫秒数，用于 _tcp_loop 计算两次 tick 之间的实际耗时
    return std::chrono::duration_cast<std::chrono::milliseconds>(now - program_start).count();
}

//! \param[in] attempt is the name of the syscall to try (for error reporting)
//! \param[in] return_value is the return value of the syscall
//! \param[in] errno_mask is any errno value that is acceptable, e.g., `EAGAIN` when reading a non-blocking fd
//! \details This function works for any syscall that returns less than 0 on error and sets errno:
//!
//! For example, to wrap a call to [open(2)](\ref man2::open), you might say:
//!
//! ~~~{.cc}
//! const int foo_fd = SystemCall("open", ::open("/tmp/foo", O_RDWR));
//! ~~~
//!
//! If you don't have permission to open the file, SystemCall will throw a std::runtime_error.
//! If you don't want to throw in that case, you can pass `EACCESS` in `errno_mask`:
//!
//! ~~~{.cc}
//! // open a file, or print an error if permission was denied
//! const int foo_fd = SystemCall("open", ::open("/tmp/foo", O_RDWR), EACCESS);
//! if (foo_fd < 0) {
//!     std::cerr << "Access to /tmp/foo was denied." << std::endl;
//! }
//! ~~~
int SystemCall(const char *attempt, const int return_value, const int errno_mask) {
    if (return_value >= 0 || errno == errno_mask) {
        return return_value;
    }

    throw unix_error(attempt);
}

//! \param[in] attempt is the name of the syscall to try (for error reporting)
//! \param[in] return_value is the return value of the syscall
//! \param[in] errno_mask is any errno value that is acceptable, e.g., `EAGAIN` when reading a non-blocking fd
//! \details see the other SystemCall() documentation for more details
int SystemCall(const string &attempt, const int return_value, const int errno_mask) {
    return SystemCall(attempt.c_str(), return_value, errno_mask);
}

//! \details A properly seeded mt19937 generator takes a lot of entropy!
//!
//! This code borrows from the following:
//!
//! - https://kristerw.blogspot.com/2017/05/seeding-stdmt19937-random-number-engine.html
//! - http://www.pcg-random.org/posts/cpps-random_device.html
mt19937 get_random_generator() {
    auto rd = random_device();
    array<uint32_t, mt19937::state_size> seed_data{};
    generate(seed_data.begin(), seed_data.end(), [&] { return rd(); });
    seed_seq seed(seed_data.begin(), seed_data.end());
    return mt19937(seed);
}

//! \note This class returns the checksum in host byte order.
//!       See https://commandcenter.blogspot.com/2012/04/byte-order-fallacy.html for rationale
//! \details This class can be used to either check or compute an Internet checksum
//! (e.g., for an IP datagram header or a TCP segment).
//!
//! The Internet checksum is defined such that evaluating inet_cksum() on a TCP segment (IP datagram, etc)
//! containing a correct checksum header will return zero. In other words, if you read a correct TCP segment
//! off the wire and pass it untouched to inet_cksum(), the return value will be 0.
//!
//! Meanwhile, to compute the checksum for an outgoing TCP segment (IP datagram, etc.), you must first set
//! the checksum header to zero, then call inet_cksum(), and finally set the checksum header to the return
//! value.
//!
//! For more information, see the [Wikipedia page](https://en.wikipedia.org/wiki/IPv4_header_checksum)
//! on the Internet checksum, and consult the [IP](\ref rfc::rfc791) and [TCP](\ref rfc::rfc793) RFCs.
// 【InternetChecksum 构造：用 initial_sum 作为伪首部的预求和种子】
//
// TCP over UDP 路径：initial_sum = 0，校验和只覆盖 TCP头+TCP数据
// TCP over IPv4 路径：initial_sum = IPv4Header::pseudo_cksum()，已预先把以下字段加进去：
//   - 源 IP 地址（拆成两个 16 位字相加）
//   - 目的 IP 地址（同上）
//   - 协议号（TCP=6）
//   - TCP 段长度
// 这样后续 add(tcp_bytes) 就自然把伪首部和 TCP 报文混合在一起算，满足 RFC 793 要求。
//
// 举例（TCP over IPv4）：
//   src=192.168.1.1(0xC0A80101), dst=192.168.1.2(0xC0A80102), proto=6, tcp_len=24
//   pseudo_cksum = (0xC0A8+0x0101) + (0xC0A8+0x0102) + 6 + 24 = 0x18371
//   InternetChecksum(0x18371).add(tcp_segment_bytes) → value() 即为最终校验和
InternetChecksum::InternetChecksum(const uint32_t initial_sum) : _sum(initial_sum) {}

// 【add()：逐字节累加，等价于对 16 位大端字流求和】
//
// Internet Checksum 把数据视为一串 16 位大端字，但为了避免按 2 字节对齐读取，
// 这里用 _parity 标志逐字节处理，效果完全等价：
//
//   字节流：[0x01] [0x02] [0x03] [0x04]
//   _parity: false  true   false  true
//
//   i=0: _parity=false → val=0x01<<8=0x0100（当前字节作为高字节）
//   i=1: _parity=true  → val=0x02          （当前字节作为低字节）
//         _sum += 0x0100 + 0x0002 = 0x0102  ← 等价于 16 位大端字 0x0102
//
//   i=2: _parity=false → val=0x03<<8=0x0300
//   i=3: _parity=true  → val=0x04
//         _sum += 0x0300 + 0x0004 = 0x0304  ← 等价于 16 位大端字 0x0304
//
//   最终 _sum = 0x0102 + 0x0304 = 0x0406
//
// _sum 用 32 位保存，是为了自然捕获 16 位字相加产生的进位，留给 value() 折叠处理。
void InternetChecksum::add(std::string_view data) {
    for (size_t i = 0; i < data.size(); i++) {
        uint16_t val = uint8_t(data[i]);
        if (not _parity) {
            val <<= 8;  // 偶数位字节：作为 16 位字的高字节
        }
        // 奇数位字节：直接加（作为低字节），_sum 32 位自然捕获进位
        _sum += val;
        _parity = !_parity;
    }
}

// 【value()：折叠进位 + 取反，得到最终 16 位校验和】
//
// 步骤 1 - 进位折叠（carry folding）：
//   32 位 _sum 的高 16 位是累积的进位，把它加回低 16 位，直到结果 ≤ 0xFFFF
//   例：_sum=0x1FFFE → (0x1FFFE>>16)+(0x1FFFE&0xFFFF) = 1+0xFFFE = 0xFFFF
//
// 步骤 2 - 取反（one's complement）：
//   发送端：checksum = ~sum，写入报文的 cksum 字段
//
// 【验证性质】：接收端把整个报文（含 cksum 字段）全部 add()，value() 应返回 0
//   原因：sum(数据) + sum(校验和字段) = sum + ~sum = 0xFFFF → ~0xFFFF = 0
//
//   举例：发送端 data=[0x01,0x02,0x03,0x04]，_sum=0x0406，checksum=~0x0406=0xFBF9
//   接收端 data=[0x01,0x02,0x03,0x04,0xFB,0xF9]
//         _sum = 0x0102 + 0x0304 + 0xFBF9 = 0xFFFF
//         value() = ~0xFFFF = 0  ✓ → parse() 里 check.value()==0 表示数据完好
uint16_t InternetChecksum::value() const {
    uint32_t ret = _sum;

    // 反复折叠直到 ≤ 0xFFFF（通常最多两次，因为 _sum 是 32 位）
    while (ret > 0xffff) {
        ret = (ret >> 16) + (ret & 0xffff);
    }

    return ~ret;  // 取反：发送时得到校验和；验证时对完好数据返回 0
}

//! \param[in] data is a pointer to the bytes to show
//! \param[in] len is the number of bytes to show
//! \param[in] indent is the number of spaces to indent
void hexdump(const uint8_t *data, const size_t len, const size_t indent) {
    const auto flags(cout.flags());
    const string indent_string(indent, ' ');
    int printed = 0;
    stringstream pchars(" ");
    cout << hex << setfill('0');
    for (unsigned i = 0; i < len; ++i) {
        if ((printed & 0xf) == 0) {
            if (printed != 0) {
                cout << "    " << pchars.str() << "\n";
                pchars.str(" ");
            }
            cout << indent_string << setw(8) << printed << ":    ";
        } else if ((printed & 1) == 0) {
            cout << ' ';
        }
        cout << setw(2) << +data[i];
        pchars << (static_cast<bool>(isprint(data[i])) ? static_cast<char>(data[i]) : '.');
        printed += 1;
    }
    const int print_rem = (16 - (printed & 0xf)) % 16;  // extra spacing before final chars
    cout << string(2 * print_rem + print_rem / 2 + 4, ' ') << pchars.str();
    cout << '\n' << endl;
    cout.flags(flags);
}

//! \param[in] data is a pointer to the bytes to show
//! \param[in] len is the number of bytes to show
//! \param[in] indent is the number of spaces to indent
void hexdump(const char *data, const size_t len, const size_t indent) {
    hexdump(reinterpret_cast<const uint8_t *>(data), len, indent);
}
