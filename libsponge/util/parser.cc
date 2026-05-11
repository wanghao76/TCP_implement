#include "parser.hh"

using namespace std;

// ParseResult 枚举转可读字符串，用于错误日志输出
string as_string(const ParseResult r) {
    static constexpr const char *_names[] = {
        "NoError",
        "BadChecksum",
        "PacketTooShort",
        "WrongIPVersion",
        "HeaderTooShort",
        "TruncatedPacket",
    };
    return _names[static_cast<size_t>(r)];
}

// 检查 buffer 中剩余字节是否足够读取 size 个字节
// 不足时设置错误状态，后续所有读取操作都会短路返回 0（不会崩溃）
void NetParser::_check_size(const size_t size) {
    if (size > _buffer.size()) {
        set_error(ParseResult::PacketTooShort);
    }
}

// 【核心模板：从 buffer 读取 T 字节大端整数】
// 网络字节序是大端（big-endian）：高字节在前，低字节在后。
// 算法：每次左移 8 位再加下一个字节，等价于从高字节到低字节依次拼接。
// 例：字节流 [0x12][0x34][0x56][0x78] → u32() = 0x12345678
//   i=0: ret=0x00<<8=0x00, ret+=0x12 → 0x12
//   i=1: ret=0x12<<8=0x1200, ret+=0x34 → 0x1234
//   i=2: ret=0x1234<<8=0x123400, ret+=0x56 → 0x123456
//   i=3: ret=0x123456<<8=0x12345600, ret+=0x78 → 0x12345678
// 读取成功后消费（remove_prefix）对应字节，游标自动后移。
template <typename T>
T NetParser::_parse_int() {
    constexpr size_t len = sizeof(T);
    _check_size(len);
    if (error()) {
        return 0;  // 已有错误则短路，不实际读取（防止越界）
    }

    T ret = 0;
    for (size_t i = 0; i < len; i++) {
        ret <<= 8;                      // 为下一个字节腾出低 8 位
        ret += uint8_t(_buffer.at(i)); // 填入当前字节
    }

    _buffer.remove_prefix(len);  // 消费已读取的字节，游标后移
    return ret;
}

// 跳过 n 个字节（用于跳过 TCP Options 等不需要解析的字段）
void NetParser::remove_prefix(const size_t n) {
    _check_size(n);
    if (error()) {
        return;
    }
    _buffer.remove_prefix(n);
}

// 【核心模板：把整数 val 以大端字节序写入字符串 s】
// 算法：从最高字节到最低字节依次提取，先写高字节。
// 例：val=0x12345678，len=4
//   i=0: (0x12345678 >> 24) & 0xFF = 0x12  ← 最高字节先写
//   i=1: (0x12345678 >> 16) & 0xFF = 0x34
//   i=2: (0x12345678 >>  8) & 0xFF = 0x56
//   i=3: (0x12345678 >>  0) & 0xFF = 0x78  ← 最低字节最后写
template <typename T>
void NetUnparser::_unparse_int(string &s, T val) {
    constexpr size_t len = sizeof(T);
    for (size_t i = 0; i < len; ++i) {
        const uint8_t the_byte = (val >> ((len - i - 1) * 8)) & 0xff;
        s.push_back(the_byte);
    }
}

// 公开接口：对外屏蔽模板细节，直接按类型调用
uint32_t NetParser::u32() { return _parse_int<uint32_t>(); }
uint16_t NetParser::u16() { return _parse_int<uint16_t>(); }
uint8_t  NetParser::u8()  { return _parse_int<uint8_t>();  }

void NetUnparser::u32(string &s, const uint32_t val) { return _unparse_int<uint32_t>(s, val); }
void NetUnparser::u16(string &s, const uint16_t val) { return _unparse_int<uint16_t>(s, val); }
void NetUnparser::u8 (string &s, const uint8_t  val) { return _unparse_int<uint8_t> (s, val); }
