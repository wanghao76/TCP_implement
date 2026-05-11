#ifndef SPONGE_LIBSPONGE_FILE_DESCRIPTOR_HH
#define SPONGE_LIBSPONGE_FILE_DESCRIPTOR_HH

#include "buffer.hh"

#include <array>
#include <cstddef>
#include <limits>
#include <memory>

// ============================================================================
// FileDescriptor —— 对内核 fd（int）的 RAII + 引用计数封装
//
// 【核心问题】内核 fd 是一个 int，但它代表一种资源（内存、连接、文件...）。
//   如果忘记 close() 就会泄漏；如果 close() 两次就会 double-free（可能关掉
//   别人的 fd，因为内核会把号码复用）。
//
// 【解决方案】两层结构：
//
//   ┌─────────────────────────────────────────┐
//   │  FileDescriptor（可移动，不可拷贝）         │
//   │  shared_ptr<FDWrapper> _internal_fd ────┼──→ FDWrapper { int _fd }
//   └─────────────────────────────────────────┘       ↑ 真正持有 fd 的地方
//         多个 FileDescriptor 可共享同一个 FDWrapper        析构时调用 close()
//
//   - FDWrapper：真正持有 fd，析构时自动 close()（RAII）。
//     禁止拷贝/移动，保证一个 FDWrapper 对应唯一一个 fd 生命周期。
//
//   - shared_ptr<FDWrapper>：引用计数。当最后一个 FileDescriptor 销毁时，
//     shared_ptr 引用计数归零，FDWrapper 析构，fd 才真正被 close()。
//
//   - FileDescriptor 允许移动（TCPSpongeSocket 中大量用 move），
//     禁止隐式拷贝（防止意外共享），但提供显式 duplicate() 共享 fd。
// ============================================================================
class FileDescriptor {
    // -----------------------------------------------------------------------
    // FDWrapper：内部类，真正"拥有"内核 fd
    // 设计为不可拷贝、不可移动：生命周期由外部 shared_ptr 唯一控制
    // -----------------------------------------------------------------------
    class FDWrapper {
      public:
        int _fd;                    //!< 内核返回的文件描述符编号（非负整数）
        bool _eof = false;          //!< 读到 EOF（read 返回 0）时置 true
        bool _closed = false;       //!< 已调用 close() 时置 true，防止重复关闭
        unsigned _read_count = 0;   //!< 累计 read 次数，EventLoop 用于检测忙循环
        unsigned _write_count = 0;  //!< 累计 write 次数，同上

        explicit FDWrapper(const int fd);
        ~FDWrapper();   // 析构时若未 closed，自动调用 close()（RAII 核心）
        void close();

        // FDWrapper 的所有权由 shared_ptr 独占管理，禁止任何形式的复制/移动
        FDWrapper(const FDWrapper &other) = delete;
        FDWrapper &operator=(const FDWrapper &other) = delete;
        FDWrapper(FDWrapper &&other) = delete;
        FDWrapper &operator=(FDWrapper &&other) = delete;
    };

    // shared_ptr：引用计数。多个 FileDescriptor 可安全共享同一个 fd，
    // 最后一个销毁时才真正 close()。
    std::shared_ptr<FDWrapper> _internal_fd;

    // 私有构造：直接接管已有的 shared_ptr（引用计数 +1），供 duplicate() 使用
    explicit FileDescriptor(std::shared_ptr<FDWrapper> other_shared_ptr);

  protected:
    // 子类（Socket 等）在每次 read/write 后调用这两个函数递增计数
    // EventLoop 通过计数变化判断某条 Rule 是否真的发生了 I/O（防止空转）
    void register_read() { ++_internal_fd->_read_count; }
    void register_write() { ++_internal_fd->_write_count; }

  public:
    // 从内核返回的 int fd 构造：包装进 FDWrapper，交给 shared_ptr 管理
    explicit FileDescriptor(const int fd);

    // 析构：shared_ptr 引用计数 -1，归零时 FDWrapper 析构自动 close fd
    ~FileDescriptor() = default;

    // 读最多 limit 字节（返回值版本，内部调用下面的引用版本）
    std::string read(const size_t limit = std::numeric_limits<size_t>::max());

    // 读最多 limit 字节到 str（调用方提供存储，避免额外拷贝）
    void read(std::string &str, const size_t limit = std::numeric_limits<size_t>::max());

    // write 的三个重载，最终都调用 write(BufferViewList, write_all)
    size_t write(const char *str, const bool write_all = true) { return write(BufferViewList(str), write_all); }
    size_t write(const std::string &str, const bool write_all = true) { return write(BufferViewList(str), write_all); }
    // write_all=true（默认）：循环写直到全部写完；false：写一次就返回（非阻塞场景用）
    size_t write(BufferViewList buffer, const bool write_all = true);

    void close() { _internal_fd->close(); }

    // 显式共享：返回新 FileDescriptor，与当前对象共享同一个 FDWrapper（引用计数 +1）
    // 用于 socketpair 后把两端分别交给不同模块持有
    FileDescriptor duplicate() const;

    // 切换阻塞模式：底层调用 fcntl(F_GETFL/F_SETFL, O_NONBLOCK)
    void set_blocking(const bool blocking_state);

    int fd_num() const { return _internal_fd->_fd; }           // 获取原始 fd 编号
    bool eof() const { return _internal_fd->_eof; }            // 是否已读到 EOF
    bool closed() const { return _internal_fd->_closed; }      // 是否已关闭
    unsigned int read_count() const { return _internal_fd->_read_count; }
    unsigned int write_count() const { return _internal_fd->_write_count; }

    // 允许移动（move 后原对象 _internal_fd 变为 nullptr，资源转移给新对象）
    // 禁止隐式拷贝（防止意外共享 fd，需共享请用 duplicate()）
    FileDescriptor(const FileDescriptor &other) = delete;
    FileDescriptor &operator=(const FileDescriptor &other) = delete;
    FileDescriptor(FileDescriptor &&other) = default;
    FileDescriptor &operator=(FileDescriptor &&other) = default;
};

//! \class FileDescriptor
//! In addition, FileDescriptor tracks EOF state and calls to FileDescriptor::read and
//! FileDescriptor::write, which EventLoop uses to detect busy loop conditions.
//!
//! For an example of FileDescriptor use, see the EventLoop class documentation.

#endif  // SPONGE_LIBSPONGE_FILE_DESCRIPTOR_HH
