#include "stream_reassembler.hh"

#include <iostream>

// ===== 流重组器（StreamReassembler）的实现 =====
//
// 核心职责：接收可能乱序、重叠、重复的数据片段，
  //           按原始顺序拼好后写入 ByteStream。

template <typename... Targs>
void DUMMY_CODE(Targs &&... /* unused */) {}

using namespace std;

// 构造函数：
//   - 用 capacity 初始化内部的 ByteStream（重组后的数据存这里）
//   - _capacity 记录总容量上限
//   - 其余计数器/标志归零
StreamReassembler::StreamReassembler(const size_t capacity)
    : _output(capacity), _capacity(capacity), _eof_index(0), _unassembled_bytes(0), _eof(false), _buf() {}

// 从暂存区删除一个片段，同时减去对应的未重组字节计数
void StreamReassembler::_buf_erase(const set<Segment>::iterator &iter) {
    _unassembled_bytes -= iter->length();
    _buf.erase(iter);
}

// 向暂存区插入一个片段，同时加上对应的未重组字节计数
void StreamReassembler::_buf_insert(const Segment &seg) {
    _unassembled_bytes += seg.length();
    _buf.insert(seg);
}

// ===== 核心函数：push_substring =====
// 这是外部调用的唯一入口，每收到一个数据片段就调用一次。
// 整体流程分 4 步：
//   第1步：处理 EOF 标志
//   第2步：裁剪 + 去重 + 存入暂存区
//   第3步：把暂存区中已经连续的片段写入 ByteStream
//   第4步：检查是否所有数据都已到齐，若是则关闭写入
void StreamReassembler::push_substring(const string &data, const size_t index, const bool eof) {
    // 第1步：如果这个片段带有 EOF 标记，记录下整个流的结束位置
    //        _eof_index = index + data.size()，即最后一个字节的下一个位置
    if (eof) {
        _eof_index = index + data.size();
        _eof = true;
    }

    // 第2步：如果数据不为空，进行裁剪、去重、合并，然后存入暂存区
    if (!data.empty()) {
        Segment seg{index, data};
        _handle_substring(seg);
    }

    // 第3步：尝试从暂存区头部取出连续的片段，写入 ByteStream
    //        条件：暂存区最小索引的片段 == first_unassembled（即刚好接上）
    //        这是一个循环，可能一次性写入多个连续片段
    while (!_buf.empty() && _buf.begin()->_idx == first_unassembled()) {
        const auto &iter = _buf.begin();
        _output.write(iter->_data);
        _buf_erase(iter);
    }

    // 第4步：如果已经收到过 EOF，且所有数据都已重组完毕
    //        （first_unassembled 追上了 _eof_index），关闭 ByteStream 的写入端
    if (_eof && first_unassembled() == _eof_index) {
        _output.end_input();
        _buf.clear();
    }
}

// ===== 处理子串：裁剪越界部分 =====
// 收到的片段可能有以下几种情况，需要分别处理：
//
//   情况1：完全越界（整个片段都在可接受范围之外）→ 直接丢弃
//          - 起始索引 >= first_unacceptable（超出容量右边界）
//          - 结束索引 < first_unassembled（已经被重组过了，是旧数据）
//
//   情况2：左侧部分越界（片段开头的一些字节已经被重组过了）
//          → 裁掉左边已处理的部分
//
//   情况3：右侧部分越界（片段末尾超出容量限制）
//          → 裁掉右边超出的部分
//
//   裁剪完后，交给 _handle_overlap 处理与暂存区的重叠
void StreamReassembler::_handle_substring(Segment &seg) {
    const size_t index = seg._idx;

    // 情况1：完全越界，直接丢弃
    if (index >= first_unacceptable() || seg.tail_idx() < first_unassembled())
        return;

    // 情况2：左侧裁剪——起始位置在已重组区域内，只保留 first_unassembled 之后的部分
    if (index < first_unassembled() && seg.tail_idx() >= first_unassembled()) {
        seg._data = seg._data.substr(first_unassembled() - index);
        seg._idx = first_unassembled();
    }

    // 情况3：右侧裁剪——末尾超出可接受范围，只保留 first_unacceptable 之前的部分
    if (index < first_unacceptable() && seg.tail_idx() >= first_unacceptable())
        seg._data = seg._data.substr(0, first_unacceptable() - index);

    // 如果暂存区为空，直接插入，不需要处理重叠
    if (_buf.empty()) {
        _buf_insert(seg);
        return;
    }

    // 暂存区不为空，需要处理与已有片段的重叠
    _handle_overlap(seg);
}

// ===== 处理重叠：与暂存区已有片段合并 =====
// 遍历暂存区中的每一个片段，检查是否与新片段 seg 有重叠：
//   - 如果有重叠，就把两者合并到 seg 中，并从暂存区删除旧片段
//   - 最后把合并后的 seg 插入暂存区
//
// 重叠判断条件（两个区间有交集）：
//   条件A：seg 的起始落在 buf 片段的范围内  (seg_index >= buf_index && seg_index <= buf_tail)
//   条件B：seg 的末尾覆盖了 buf 片段的开头  (seg_tail >= buf_index && seg_index <= buf_index)
// 条件B示例：
// 索引:    2  3  4  5  6  7  8  9  10 11 12
// seg:     [===========]
//          seg_index=2  seg_tail=7
// buf:              [===========]
//                   buf_index=5  buf_tail=10
void StreamReassembler::_handle_overlap(Segment &seg) {
    const size_t seg_index = seg._idx;
    const size_t seg_tail = seg.tail_idx();

    for (auto iter = _buf.begin(); iter != _buf.end();) {
        const size_t buf_index = iter->_idx;
        const size_t buf_tail = iter->tail_idx();

        // 判断 seg 和当前暂存片段是否有重叠
        if ((seg_index <= buf_tail && seg_index >= buf_index) || (seg_tail >= buf_index && seg_index <= buf_index)) {
            _merge_seg(seg, *iter);  // 合并到 seg 中
            _buf_erase(iter++);      // 从暂存区删除旧片段（注意 iter++ 避免迭代器失效）
        } else
            ++iter;
    }

    // 所有重叠片段合并完毕，将最终的 seg 插入暂存区
    _buf_insert(seg);
}

// ===== 合并两个重叠的片段 =====
// seg1 是新传入的片段，seg2 是暂存区中已有的片段
// 合并结果存到 seg1 中
//
// 共有 4 种重叠情况（seg1 完全包含 seg2 的情况不需要处理，seg1 本身已经够了）：
//
// 情况1：seg1 在左，seg2 在右，部分重叠
//        seg1:  [----====]
//        seg2:       [====----]
//        结果:  [----====----]
//        → 取 seg1 的左边独有部分 + seg2 的全部
//
// 情况2：seg1 在右，seg2 在左，部分重叠
//        seg1:       [====----]
//        seg2:  [----====]
//        结果:  [----====----]
//        → 取 seg2 的全部 + seg1 的右边独有部分
//
// 情况3：seg1 被 seg2 完全包含
//        seg1:     [====]
//        seg2:  [----------]
//        结果:  [----------]
//        → 直接用 seg2 替换 seg1
void StreamReassembler::_merge_seg(Segment &seg1, const Segment &seg2) {
    const size_t seg1_tail = seg1.tail_idx();
    const size_t seg2_tail = seg2.tail_idx();

    // 情况1：seg1 起始更靠左，seg2 末尾更靠右（seg1左 + seg2全部）
    if (seg1._idx < seg2._idx && seg1_tail <= seg2_tail) {
        seg1._data = seg1._data.substr(0, seg2._idx - seg1._idx) + seg2._data;
    }
    // 情况2：seg2 起始更靠左，seg1 末尾更靠右（seg2全部 + seg1右）
    else if (seg1._idx >= seg2._idx && seg1_tail > seg2_tail) {
        seg1._data = seg2._data + seg1._data.substr(seg2._idx + seg2.length() - seg1._idx);
        seg1._idx = seg2._idx;
    }
    // 情况3：seg1 被 seg2 完全包含，直接用 seg2 替代
    else if (seg1._idx >= seg2._idx && seg1_tail <= seg2_tail) {
        seg1._data = seg2._data;
        seg1._idx = seg2._idx;
    }
    // 隐含情况4：seg2 被 seg1 完全包含 → 不需要做任何事，seg1 已经涵盖了 seg2
}

// 返回暂存区中未重组的字节数
size_t StreamReassembler::unassembled_bytes() const { return _unassembled_bytes; }

// 暂存区是否为空
bool StreamReassembler::empty() const { return _buf.empty(); }
