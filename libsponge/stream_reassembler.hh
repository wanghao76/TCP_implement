#ifndef SPONGE_LIBSPONGE_STREAM_REASSEMBLER_HH
#define SPONGE_LIBSPONGE_STREAM_REASSEMBLER_HH

#include "byte_stream.hh"

#include <cstdint>
#include <set>
#include <string>

//! \brief 流重组器（StreamReassembler）
//!
//! 网络传输中，数据包可能**乱序到达**，也可能**重叠**或**重复**。
//! 本模块的任务：接收这些乱七八糟的数据片段（子串），
//! 将它们按照原始顺序拼装好，然后写入一个有序的 ByteStream 中。
//!
//! 打个比方：你收到一本书的散页，页码可能乱序、可能重复、可能部分重叠，
//! 流重组器的工作就是把这些散页按页码排好，依次交给读者（ByteStream）。
class StreamReassembler {
  private:
    // ===== 内部数据结构：Segment（数据片段） =====
    // 每个 Segment 代表一段连续的字节数据，记录了：
    //   - _idx：这段数据在原始字节流中的起始位置（类似"页码"）
    //   - _data：这段数据的实际内容
    struct Segment {
        size_t _idx;          // 起始索引（在整个字节流中的位置）
        std::string _data;    // 数据内容

        Segment() : _idx(0), _data() {}
        Segment(size_t index, const std::string &data) : _idx(index), _data(data) {}

        size_t length() const { return _data.length(); }        // 数据长度
        size_t tail_idx() const { return _idx + length() - 1; } // 最后一个字节的索引

        // 按起始索引排序，这样 set 中的 Segment 自动按位置从小到大排列
        bool operator<(const Segment &seg) const { return this->_idx < seg._idx; }
    };

  private:
    // ===== 私有成员变量 =====

    ByteStream _output;            // 输出字节流：重组好的数据写入这里，供上层读取
    size_t _capacity;              // 容量上限：ByteStream 中已有的 + 暂存区中等待的，总和不能超过这个值
    size_t _eof_index;             // EOF 的位置：整个流最后一个字节的下一个索引
    size_t _unassembled_bytes;     // 暂存区中还没被写入 ByteStream 的字节总数
    bool _eof;                     // 是否收到过 EOF 标志
    std::set<Segment> _buf;        // 暂存区：用有序集合存储还不能写入的乱序片段（按索引自动排序）

    // ===== 私有辅助函数 =====

    //! 从暂存区中删除一个片段，并更新 _unassembled_bytes 计数
    void _buf_erase(const std::set<Segment>::iterator &iter);

    //! 处理收到的子串：裁剪越界部分，然后交给 _handle_overlap 处理重叠
    void _handle_substring(Segment &seg);

    //! 处理新片段与暂存区中已有片段的重叠，合并后插入暂存区
    void _handle_overlap(Segment &seg);

    //! 向暂存区插入一个片段，并更新 _unassembled_bytes 计数
    void _buf_insert(const Segment &seg);

    //! 合并两个有重叠的片段：将 seg2 的内容合并到 seg1 中
    void _merge_seg(Segment &seg1, const Segment &seg2);

  public:
    //! 构造函数：创建一个容量为 capacity 的流重组器
    //! 注意：这个 capacity 同时限制了「已重组写入 ByteStream 但还没被读走的字节」
    //!       和「暂存区中等待重组的字节」的总和
    StreamReassembler(const size_t capacity);

    //! 核心接口：接收一个子串（数据片段）
    //!
    //! \param data  数据内容
    //! \param index 这段数据的第一个字节在整个流中的索引位置
    //! \param eof   如果为 true，表示这段数据的最后一个字节就是整个流的最后一个字节
    //!
    //! 收到后，重组器会：
    //!   1. 裁剪掉越界/已处理的部分
    //!   2. 处理与暂存区已有片段的重叠，合并
    //!   3. 如果暂存区头部片段刚好接上已写入的位置，就把它写入 ByteStream
    //!   4. 如果所有数据都到齐了（到达 EOF），关闭 ByteStream 的写入端
    void push_substring(const std::string &data, const uint64_t index, const bool eof);

    //! 获取输出字节流的引用（供上层读取重组好的数据）
    const ByteStream &stream_out() const { return _output; }
    ByteStream &stream_out() { return _output; }

    //! 暂存区中还有多少字节没被重组写入 ByteStream
    //! 注意：同一个位置的字节即使被 push 多次，也只计数一次
    size_t unassembled_bytes() const;

    //! 暂存区是否为空（没有任何片段在等待重组）
    bool empty() const;

    // ===== 三个关键位置指针 =====
    //
    //  已读取区       |  ByteStream中待读  |    暂存区（乱序片段）    |  不可接受区
    //  [已pop的数据]  |  [已重组未读的数据] |  [等待重组的乱序片段]    |  [超出容量，丢弃]
    //  ^              ^                    ^                        ^
    //  0        first_unread       first_unassembled         first_unacceptable
    //

    //! 第一个还没被读者读走的字节索引 = bytes_read()
    size_t first_unread() const { return _output.bytes_read(); }

    //! 第一个还没被重组的字节索引 = bytes_written()（下一个期望写入的位置）
    size_t first_unassembled() const { return _output.bytes_written(); }

    //! 第一个不可接受的字节索引 = first_unread + capacity（超过这个位置的数据直接丢弃）
    size_t first_unacceptable() const { return first_unread() + _capacity; }
};

#endif  // SPONGE_LIBSPONGE_STREAM_REASSEMBLER_HH
