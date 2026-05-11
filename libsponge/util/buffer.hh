#ifndef SPONGE_LIBSPONGE_BUFFER_HH
#define SPONGE_LIBSPONGE_BUFFER_HH

#include <algorithm>
#include <deque>
#include <memory>
#include <numeric>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/uio.h>
#include <vector>

// ============================================================================
// 三个 buffer 的分工（避免混淆）：
//
//  ByteStream::_buff (deque<char>)
//    → 有序字节流缓冲区，FIFO，供应用层 read/write 使用
//    → 数据已经是正确顺序，直接存字节就够了
//
//  StreamReassembler::_buf (set<Segment>)
//    → 乱序暂存区，存放还没轮到的数据片段
//    → 需要按索引排序和合并，所以用 set
//
//  Buffer / BufferList / BufferViewList（本文件）
//    → 网络 I/O 层的零拷贝工具，用于 TCPSegment 的序列化和发送
//    → 解决的问题：封包时需要在数据前面"拼接"头部，若每次都拷贝数据代价太高
//    → 核心思路：用引用计数 + 偏移量，多个对象共享同一块内存，逻辑上拼接但物理上不移动数据
//
// 数据流方向示意：
//   网络收到 UDP 包
//     → UDPSocket::recv() 返回 payload string
//     → Buffer(move(string))         ← 零拷贝接管
//     → TCPSegment::parse(buffer)    ← 从 buffer 解析头部，剩余部分作为 payload
//     → segment_received()           ← 交给 TCPConnection
//
//   TCPConnection 要发包
//     → TCPSegment::serialize()      ← 返回 BufferList（头部 + payload，两段内存）
//     → adapter.write(segment)
//     → writev(iovecs)               ← 一次系统调用发送不连续的两段内存（scatter-gather）
// ============================================================================

// ============================================================================
// Buffer —— 引用计数的只读字符串，支持从头部无拷贝地丢弃字节
//
// 【问题】parse TCP 头时需要"消费"头部字节，剩余部分作为 payload 继续用。
//   如果每次都 substr() 拷贝，性能差。
//
// 【解决】共享同一个 string，用 _starting_offset 记录"从哪里开始读"：
//
//   shared_ptr<string> _storage → "hello world"（原始数据，引用计数管理生命周期）
//   _starting_offset = 0        → str() = "hello world"
//   remove_prefix(6)            → _starting_offset = 6
//   str()                       → "world"（没有拷贝，只是移动了窗口）
//
//   多个 Buffer 可以 shared_ptr 共享同一个 string，都销毁后内存才释放。
// ============================================================================
class Buffer {
  private:
    std::shared_ptr<std::string> _storage{};  // 引用计数管理的原始数据
    size_t _starting_offset{};                // 当前有效数据的起始位置

  public:
    Buffer() = default;

    // 接管一个 string（move，不拷贝），包装进 shared_ptr
    Buffer(std::string &&str) noexcept : _storage(std::make_shared<std::string>(std::move(str))) {}

    // str()：返回从 _starting_offset 开始的视图（string_view，零拷贝）
    std::string_view str() const {
        if (not _storage) {
            return {};
        }
        return {_storage->data() + _starting_offset, _storage->size() - _starting_offset};
    }

    // 自定义隐式转换。
    operator std::string_view() const { return str(); }

    uint8_t at(const size_t n) const { return str().at(n); }
    size_t size() const { return str().size(); }
    std::string copy() const { return std::string(str()); }

    // 从头部丢弃 n 字节：只移动偏移量，不拷贝数据
    // 当偏移量到达末尾时释放 shared_ptr（最后一个引用销毁后内存释放）
    void remove_prefix(const size_t n);
};

// ============================================================================
// BufferList —— 不连续的只读字符串（多段内存的逻辑拼接）
//
// 【问题】TCP 封包：头部（TCPHeader）和载荷（payload）存在两块不同的内存里。
//   如果要合并成一块再发送，需要一次 memcpy。
//
// 【解决】用 deque<Buffer> 把多段内存串在一起，逻辑上是一整个包，物理上不移动数据。
//   writev/sendmsg 系统调用天然支持"scatter-gather"（分散发送），
//   BufferViewList::as_iovecs() 把各段转成 iovec 数组直接传给系统调用。
//
// 封包示意：
//   BufferList packet;
//   packet.append(BufferList(header_bytes));   // 头部
//   packet.append(BufferList(payload));        // 载荷
//   → _buffers = [Buffer("header"), Buffer("payload")]  两段内存，不合并
// ============================================================================
class BufferList {
  private:
    std::deque<Buffer> _buffers{};  // 各段 Buffer，按顺序排列

  public:
    BufferList() = default;
    BufferList(Buffer buffer) : _buffers{buffer} {}
    BufferList(std::string &&str) noexcept {
        Buffer buf{std::move(str)};
        append(buf);
    }

    const std::deque<Buffer> &buffers() const { return _buffers; }
    void append(const BufferList &other);

    // 转为单个 Buffer（要求只有一段，否则抛异常）
    // 多段时请用 concatenate()
    operator Buffer() const;

    void remove_prefix(size_t n);
    size_t size() const;

    // 把所有段拷贝合并成一个 string（会分配内存 + 拷贝，仅在必要时使用）
    std::string concatenate() const;
};

// ============================================================================
// BufferViewList —— 不拥有数据的临时视图，专门用于系统调用
//
// 与 BufferList 的区别：
//   BufferList  拥有数据（shared_ptr），生命周期由它管理。
//   BufferViewList 只是借用（string_view），不影响数据生命周期，用完即扔
//
// 用途：
//   FileDescriptor::write(BufferViewList) → as_iovecs() → ::writev()
//   UDPSocket::sendto(BufferViewList)     → as_iovecs() → ::sendmsg()
//   这样从 BufferList 到系统调用全程零拷贝。
// ============================================================================
class BufferViewList {
    std::deque<std::string_view> _views{};

  public:
    // 从各种来源构造视图（均为零拷贝）
    BufferViewList(const std::string &str) : BufferViewList(std::string_view(str)) {}
    BufferViewList(const char *s) : BufferViewList(std::string_view(s)) {}
    BufferViewList(const BufferList &buffers);
    BufferViewList(std::string_view str) { _views.push_back({const_cast<char *>(str.data()), str.size()}); }

    void remove_prefix(size_t n);
    size_t size() const;

    // 转成 iovec 数组，直接传给 writev/sendmsg 实现 scatter-gather 发送
    std::vector<iovec> as_iovecs() const;
};

#endif  // SPONGE_LIBSPONGE_BUFFER_HH
