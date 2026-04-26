#ifndef SPONGE_LIBSPONGE_BYTE_STREAM_HH
#define SPONGE_LIBSPONGE_BYTE_STREAM_HH

#include <deque>
#include <string>

//! \brief 有序字节流
//!
//! 这是一个**有限容量**的内存字节流，模型类似一根水管：
//!   - 一端是「写入端（input）」：写者往里塞数据
//!   - 另一端是「读取端（output）」：读者从这头取数据
//!   - 数据按写入顺序排列，先写先读（FIFO，先进先出）
//!   - 写者可以调用 end_input() 表示"我写完了"，之后不能再写入
//!   - 当写者结束且缓冲区被读空时，读者会看到 eof（文件结束）
class ByteStream {
  private:
    // ===== 私有成员变量 =====

    std::deque<char> _buff;   // 缓冲区：双端队列存储字节，尾部写入，头部读出
    size_t capacity;          // 容量上限：缓冲区最多能存多少字节
    size_t bytes_r;           // 累计读取量：历史上一共从缓冲区中取走了多少字节
    size_t bytes_w;           // 累计写入量：历史上一共往缓冲区中写入了多少字节
    bool _end_input;          // 写入结束标志：写者是否已经声明"不再写入"
    bool _error{};            // 错误标志：该流是否发生过错误

  public:
    //! 构造函数：创建一个容量为 capacity 字节的字节流
    ByteStream(const size_t capacity);

    // ===== 写入端接口（供写者使用） =====

    //! 向字节流中写入数据。
    //! 如果缓冲区剩余空间不够，则只写入能放下的部分。
    //! \param data 要写入的字符串
    //! \returns 实际成功写入的字节数
    size_t write(const std::string &data);

    //! 查询缓冲区还能再写入多少字节（剩余容量）
    //! \returns 剩余可写字节数 = capacity - 当前缓冲区大小
    size_t remaining_capacity() const;

    //! 写者调用此函数，表示"我已经写完了，不会再写入任何数据"
    void end_input();

    //! 标记该字节流发生了错误
    void set_error() { _error = true; }

    // ===== 读取端接口（供读者使用） =====

    //! 查看（但不移除）缓冲区开头的 len 个字节
    //! 类似"偷看"操作，数据仍然留在缓冲区中
    //! \param len 想要查看的字节数
    //! \returns 包含这些字节的字符串（如果不足 len 个，则返回全部）
    std::string peek_output(const size_t len) const;

    //! 从缓冲区头部移除 len 个字节（丢弃，不返回）
    //! \param len 要移除的字节数
    void pop_output(const size_t len);

    //! 读取操作 = 先 peek 再 pop，即拷贝并移除缓冲区开头的 len 个字节
    //! \param len 要读取的字节数
    //! \returns 读取到的字符串
    std::string read(const size_t len);

    //! 写入端是否已经结束（写者是否调用过 end_input）
    bool input_ended() const;

    //! 该字节流是否发生过错误
    bool error() const { return _error; }

    //! 当前缓冲区中有多少字节可供读取
    size_t buffer_size() const;

    //! 缓冲区是否为空（没有任何数据可读）
    bool buffer_empty() const;

    //! 是否到达"文件末尾"：写入已结束 且 缓冲区已被读空
    //! 只有两个条件同时满足才返回 true
    bool eof() const;

    // ===== 统计信息 =====

    //! 历史累计写入的总字节数
    size_t bytes_written() const;

    //! 历史累计读取（pop）的总字节数
    size_t bytes_read() const;
};

#endif  // SPONGE_LIBSPONGE_BYTE_STREAM_HH
