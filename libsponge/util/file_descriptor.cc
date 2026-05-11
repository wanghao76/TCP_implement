#include "file_descriptor.hh"

#include "util.hh"

#include <algorithm>
#include <fcntl.h>
#include <iostream>
#include <stdexcept>
#include <sys/uio.h>
#include <unistd.h>

using namespace std;

//! \param[in] fd is the file descriptor number returned by [open(2)](\ref man2::open) or similar
FileDescriptor::FDWrapper::FDWrapper(const int fd) : _fd(fd) {
    if (fd < 0) {
        // OS 所有系统调用失败时返回 -1，这里做最后防线
        throw runtime_error("invalid fd number:" + to_string(fd));
    }
}

void FileDescriptor::FDWrapper::close() {
    SystemCall("close", ::close(_fd));
    _eof = _closed = true;  // 标记已关闭，防止析构函数重复 close
}

FileDescriptor::FDWrapper::~FDWrapper() {
    try {
        if (_closed) {
            return;  // 已手动 close()，跳过，防止 double-close
        }
        close();  // RAII 核心：忘记手动 close 时，析构兜底
    } catch (const exception &e) {
        // 析构函数不能抛异常（会导致 std::terminate），只能打印
        std::cerr << "Exception destructing FDWrapper: " << e.what() << std::endl;
    }
}

//! \param[in] fd is the file descriptor number returned by [open(2)](\ref man2::open) or similar
// 从 int fd 构造：把裸 fd 包进 FDWrapper，交给 shared_ptr 管理生命周期
FileDescriptor::FileDescriptor(const int fd) : _internal_fd(make_shared<FDWrapper>(fd)) {}

// 共享已有 FDWrapper：引用计数 +1，两个 FileDescriptor 共享同一个 fd
// 只有 duplicate() 使用，外部不直接调用
FileDescriptor::FileDescriptor(shared_ptr<FDWrapper> other_shared_ptr) : _internal_fd(move(other_shared_ptr)) {}

// 显式共享：将 _internal_fd（shared_ptr）传给新对象 → 引用计数 +1
// 与 move 的区别：move 后原对象失效；duplicate 后两者都有效，共享同一 fd
FileDescriptor FileDescriptor::duplicate() const { return FileDescriptor(_internal_fd); }

//! \param[in] limit is the maximum number of bytes to read; fewer bytes may be returned
//! \param[out] str is the string to be read
void FileDescriptor::read(std::string &str, const size_t limit) {
    constexpr size_t BUFFER_SIZE = 1024 * 1024;  // 单次最多读 1MB，防止无限分配
    const size_t size_to_read = min(BUFFER_SIZE, limit);
    str.resize(size_to_read);  // 提前分配好空间，让 read() 直接写入，避免二次拷贝

    ssize_t bytes_read = SystemCall("read", ::read(fd_num(), str.data(), size_to_read));
    if (limit > 0 && bytes_read == 0) {
        // read 返回 0 且不是因为 limit=0：说明对端关闭连接（EOF）
        _internal_fd->_eof = true;
    }
    if (bytes_read > static_cast<ssize_t>(size_to_read)) {
        throw runtime_error("read() read more than requested");
    }
    str.resize(bytes_read);  // 收缩到实际读到的字节数（可能比预分配少）

    register_read();  // 计数 +1，EventLoop 用来检测 Rule 是否真的发生了 I/O
}

//! \param[in] limit is the maximum number of bytes to read; fewer bytes may be returned
//! \returns a vector of bytes read
string FileDescriptor::read(const size_t limit) {
    string ret;

    read(ret, limit);

    return ret;
}

size_t FileDescriptor::write(BufferViewList buffer, const bool write_all) {
    size_t total_bytes_written = 0;

    do {
        // writev：scatter-gather I/O，一次系统调用写多段不连续缓冲区（避免拷贝合并）
        auto iovecs = buffer.as_iovecs();
        const ssize_t bytes_written = SystemCall("writev", ::writev(fd_num(), iovecs.data(), iovecs.size()));

        if (bytes_written == 0 and buffer.size() != 0) {
            // 缓冲区非空却写了 0 字节：fd 异常（管道对端关闭等），直接报错
            throw runtime_error("write returned 0 given non-empty input buffer");
        }
        if (bytes_written > ssize_t(buffer.size())) {
            throw runtime_error("write wrote more than length of input buffer");
        }

        register_write();

        buffer.remove_prefix(bytes_written);  // 消费已写出的部分，缓冲区前移
        total_bytes_written += bytes_written;

    // write_all=true（阻塞 fd 默认行为）：循环直到全部写完
    // write_all=false（非阻塞场景，如 _thread_data 写管道）：写一次就返回，由调用方处理剩余
    } while (write_all and buffer.size());

    return total_bytes_written;
}

void FileDescriptor::set_blocking(const bool blocking_state) {
    // F_GETFL：读取当前 flag（含 O_NONBLOCK 等标志位）
    int flags = SystemCall("fcntl", fcntl(fd_num(), F_GETFL));
    if (blocking_state) {
        // 设置为阻塞：清除 O_NONBLOCK 位
        // flags ^= (flags & O_NONBLOCK) 等价于 flags &= ~O_NONBLOCK，但只在该位为 1 时清除
        flags ^= (flags & O_NONBLOCK);
    } else {
        // 设置为非阻塞：将 O_NONBLOCK 位置 1
        flags |= O_NONBLOCK;
    }
    // F_SETFL：写回修改后的 flag
    SystemCall("fcntl", fcntl(fd_num(), F_SETFL, flags));
}
