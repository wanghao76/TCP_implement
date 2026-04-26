#include "byte_stream.hh"

// ===== 字节流（ByteStream）的实现 =====
//
// 这是一个有限容量、先进先出的内存字节流。
// 内部用 deque<char>（双端队列）作为缓冲区：
//   写入时从队列尾部 push_back，读取时从队列头部 pop_front。
// 这样天然保证了 FIFO 顺序。

template <typename... Targs>
void DUMMY_CODE(Targs &&... /* unused */) {}

using namespace std;

// 构造函数：初始化缓冲区为空，设置容量上限，读写计数器归零，状态标志为 false
ByteStream::ByteStream(const size_t _capacity)
    : _buff(), capacity(_capacity), bytes_r(0), bytes_w(0), _end_input(false), _error(false) {}

// 写入操作：将字符串 data 写入字节流
// 如果写入端已关闭（end_input），直接返回 0，不允许再写
// 实际写入量 = min(data长度, 剩余容量)，多出来的部分直接丢弃
// 逐字符 push_back 到 deque 尾部，并累加写入计数器
size_t ByteStream::write(const string &data) {
    if (input_ended())
        return 0;
    size_t write_size = min(data.size(), remaining_capacity());
    bytes_w += write_size;

    for (size_t i = 0; i < write_size; i++)
        _buff.push_back(data[i]);
    return write_size;
}

// 查看操作：返回缓冲区开头的 len 个字节（不移除）
// 实际返回的长度 = min(len, 缓冲区当前大小)
// 通过迭代器区间构造 string 来拷贝数据
string ByteStream::peek_output(const size_t len) const {
    size_t peek_size = min(len, _buff.size());

    return string(_buff.begin(), _buff.begin() + peek_size);
}

// 弹出操作：从缓冲区头部移除 len 个字节（丢弃，不返回）
// 实际移除量 = min(len, 缓冲区当前大小)
// 逐个 pop_front，并累加读取计数器
void ByteStream::pop_output(const size_t len) {
    size_t pop_size = min(len, _buff.size());
    bytes_r += pop_size;

    for (size_t i = 0; i < pop_size; i++)
        _buff.pop_front();
}

// 读取操作 = peek + pop：先拷贝开头 len 个字节，再从缓冲区移除它们
std::string ByteStream::read(const size_t len) {
    string r;
    r = this->peek_output(len);
    this->pop_output(len);

    return r;
}

// 写者调用：标记写入结束，之后 write() 将不再接受任何数据
void ByteStream::end_input() { _end_input = true; }

// 查询写入端是否已经关闭
bool ByteStream::input_ended() const { return _end_input; }

// 当前缓冲区中有多少字节（可供读取的数据量）
size_t ByteStream::buffer_size() const { return _buff.size(); }

// 缓冲区是否为空
bool ByteStream::buffer_empty() const { return _buff.empty(); }

// EOF 判断：写入已结束 且 缓冲区已被读空，才算到达文件末尾
bool ByteStream::eof() const { return input_ended() && buffer_empty(); }

// 历史累计写入的总字节数（包括已经被读走的）
size_t ByteStream::bytes_written() const { return bytes_w; }

// 历史累计读取（pop）的总字节数
size_t ByteStream::bytes_read() const { return bytes_r; }

// 剩余容量 = 总容量 - 缓冲区当前字节数
size_t ByteStream::remaining_capacity() const { return capacity - _buff.size(); }
