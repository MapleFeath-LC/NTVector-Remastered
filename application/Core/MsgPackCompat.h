#pragma once
//  MsgPackCompat —— 与部署侧 python312/Lib/site-packages/umsgpack.py
//  （compatibility = True）**逐字节等价**的 msgpack 编解码（纯 C++，无 Python 依赖）
//    GetStartType / GetMCPCheckNum）。迁到 C++ 后必须自己编解码，且必须**逐字节
//  ⚠ 关键契约（真身 umsgpack.py 第 84-107 行 `_pack_str`）：
//      **绝不写 0xD9(str8)** —— Py2 时代的服务端解析器不认识 str8，会整体错位。
//  ⚠ 整数编码（真身第 54-81 行 `_pack_int`）必须用**最短形式**，且负数只走
//  ⚠ 字典必须**保序**：Python 3.7+ 的 dict 保插入序，`_pack_dict` 按 items()

#include <cstdint>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

// ---------------------------------------------------------------- 值模型

struct MpValue {
    enum Type { NIL = 0, BOOL, INT, DOUBLE, STR, BIN, ARRAY, MAP };

    Type type = NIL;
    bool b = false;
    int64_t i = 0;
    double d = 0.0;
    std::string s;                                     // STR 存 UTF-8 字节；BIN 存原始字节
    std::vector<MpValue> arr;                          // ARRAY
    std::vector<std::pair<MpValue, MpValue> > map;     // MAP（保序）

    MpValue() {}
    static MpValue make_nil() { return MpValue(); }
    static MpValue make_bool(bool v) { MpValue m; m.type = BOOL; m.b = v; return m; }
    static MpValue make_int(int64_t v) { MpValue m; m.type = INT; m.i = v; return m; }
    static MpValue make_double(double v) { MpValue m; m.type = DOUBLE; m.d = v; return m; }
    static MpValue make_str(const std::string& v) { MpValue m; m.type = STR; m.s = v; return m; }
    static MpValue make_bin(const std::string& v) { MpValue m; m.type = BIN; m.s = v; return m; }
    static MpValue make_array() { MpValue m; m.type = ARRAY; return m; }
    static MpValue make_map() { MpValue m; m.type = MAP; return m; }

    bool is_nil()   const { return type == NIL; }
    bool is_array() const { return type == ARRAY; }
    bool is_map()   const { return type == MAP; }
    bool is_str()   const { return type == STR; }

    void push(const MpValue& v) { arr.push_back(v); }
    void set(const MpValue& k, const MpValue& v) { map.push_back(std::make_pair(k, v)); }

    // 数组下标（越界返回静态 nil，调用方可用 is_nil 判定）
    const MpValue& at(size_t idx) const {
        static const MpValue kNil;
        return idx < arr.size() ? arr[idx] : kNil;
    }
};

// ---------------------------------------------------------------- UTF-8 判定
//
// 真身 umsgpack.py `_unpack_str`：raw(fixraw/raw16/raw32) 先按 **严格 UTF-8** 解码，
// 成功得 str，失败则**回退按 binary 返回**（返回 bytes 而非抛错）。这条回退有实际后果：
// 解出的 bytes 在重打包时走 `_pack_bin`(0xC4/0xC5/0xC6)，与原始 raw 编码**不同字节**。
// 因此「解包 -> 改两个字段 -> 原样重打包」的 GetStartType 分支必须复刻这条回退，
// 否则含非 UTF-8 字段的载荷重打包后会与服务端期望的线格式错位。
//
// 判定口径对齐 CPython 严格解码：拒绝续字节缺失/错位、overlong、U+D800..U+DFFF、>U+10FFFF。
inline bool MpIsValidUtf8(const std::string& s) {
    const unsigned char* p = reinterpret_cast<const unsigned char*>(s.data());
    const size_t n = s.size();
    size_t i = 0;
    while (i < n) {
        const unsigned char c = p[i];
        if (c < 0x80) { ++i; continue; }
        size_t extra;
        uint32_t cp, min_cp;
        if ((c & 0xE0) == 0xC0)      { extra = 1; cp = (uint32_t)(c & 0x1F); min_cp = 0x80; }
        else if ((c & 0xF0) == 0xE0) { extra = 2; cp = (uint32_t)(c & 0x0F); min_cp = 0x800; }
        else if ((c & 0xF8) == 0xF0) { extra = 3; cp = (uint32_t)(c & 0x07); min_cp = 0x10000; }
        else return false;                       // 0x80..0xBF 孤立续字节 / 0xF8..0xFF 非法首字节
        if (i + extra >= n) return false;        // 序列在末尾被截断
        for (size_t k = 1; k <= extra; ++k) {
            const unsigned char cc = p[i + k];
            if ((cc & 0xC0) != 0x80) return false;
            cp = (cp << 6) | (uint32_t)(cc & 0x3F);
        }
        if (cp < min_cp) return false;                       // overlong 编码
        if (cp > 0x10FFFF) return false;                     // 超出 Unicode 码位上限
        if (cp >= 0xD800 && cp <= 0xDFFF) return false;      // UTF-16 代理区不可出现在 UTF-8 中
        i += extra + 1;
    }
    return true;
}

// raw 读入 -> str / bytes 二选一（复刻 `_unpack_str`）
inline MpValue MpMakeStrOrBin(const std::string& raw) {
    return MpIsValidUtf8(raw) ? MpValue::make_str(raw) : MpValue::make_bin(raw);
}

// ---------------------------------------------------------------- 写入器

class MpWriter {
public:
    std::vector<uint8_t> buf;

    void put_u8(uint8_t v) { buf.push_back(v); }
    void put_be16(uint16_t v) { put_u8((uint8_t)(v >> 8)); put_u8((uint8_t)(v & 0xFF)); }
    void put_be32(uint32_t v) {
        put_u8((uint8_t)(v >> 24)); put_u8((uint8_t)((v >> 16) & 0xFF));
        put_u8((uint8_t)((v >> 8) & 0xFF)); put_u8((uint8_t)(v & 0xFF));
    }
    void put_be64(uint64_t v) {
        put_be32((uint32_t)(v >> 32)); put_be32((uint32_t)(v & 0xFFFFFFFFu));
    }
    void put_bytes(const std::string& s) {
        for (size_t k = 0; k < s.size(); ++k) put_u8((uint8_t)s[k]);
    }

    void write_nil() { put_u8(0xC0); }
    void write_bool(bool v) { put_u8(v ? 0xC3 : 0xC2); }

    // _pack_int：最短形式；负数只有 int8/16/32/64
    void write_int(int64_t n) {
        if (n >= 0) {
            const uint64_t u = (uint64_t)n;
            if (u <= 0x7FULL)            { put_u8((uint8_t)u); }
            else if (u <= 0xFFULL)       { put_u8(0xCC); put_u8((uint8_t)u); }
            else if (u <= 0xFFFFULL)     { put_u8(0xCD); put_be16((uint16_t)u); }
            else if (u <= 0xFFFFFFFFULL) { put_u8(0xCE); put_be32((uint32_t)u); }
            else                         { put_u8(0xCF); put_be64(u); }
        } else {
            if (n >= -32)             { put_u8((uint8_t)(0x100 + n)); }   // 0xE0..0xFF
            else if (n >= -0x80)      { put_u8(0xD0); put_u8((uint8_t)(int8_t)n); }
            else if (n >= -0x8000)    { put_u8(0xD1); put_be16((uint16_t)(int16_t)n); }
            else if (n >= -0x80000000LL) { put_u8(0xD2); put_be32((uint32_t)(int32_t)n); }
            else                      { put_u8(0xD3); put_be64((uint64_t)n); }
        }
    }

    void write_double(double v) {
        uint64_t bits = 0;
        std::memcpy(&bits, &v, 8);
        put_u8(0xCB); put_be64(bits);
    }

    // _pack_str（compatibility=True）：32..255 走 raw16 而不是 str8
    void write_str(const std::string& s) {
        const size_t n = s.size();
        if (n <= 31)        { put_u8((uint8_t)(0xA0 | n)); }
        else if (n <= 0xFFFF) { put_u8(0xDA); put_be16((uint16_t)n); }
        else                { put_u8(0xDB); put_be32((uint32_t)n); }
        put_bytes(s);
    }

    // _pack_bin
    void write_bin(const std::string& s) {
        const size_t n = s.size();
        if (n <= 0xFF)        { put_u8(0xC4); put_u8((uint8_t)n); }
        else if (n <= 0xFFFF) { put_u8(0xC5); put_be16((uint16_t)n); }
        else                  { put_u8(0xC6); put_be32((uint32_t)n); }
        put_bytes(s);
    }

    void write_array_header(size_t n) {
        if (n <= 15)          { put_u8((uint8_t)(0x90 | n)); }
        else if (n <= 0xFFFF) { put_u8(0xDC); put_be16((uint16_t)n); }
        else                  { put_u8(0xDD); put_be32((uint32_t)n); }
    }

    void write_map_header(size_t n) {
        if (n <= 15)          { put_u8((uint8_t)(0x80 | n)); }
        else if (n <= 0xFFFF) { put_u8(0xDE); put_be16((uint16_t)n); }
        else                  { put_u8(0xDF); put_be32((uint32_t)n); }
    }

    // 递归写一个完整值（等价 umsgpack._pack）
    void write_value(const MpValue& v) {
        switch (v.type) {
            case MpValue::NIL:    write_nil(); break;
            case MpValue::BOOL:   write_bool(v.b); break;   // 必须排在 INT 之前语义上（此处靠类型区分）
            case MpValue::INT:    write_int(v.i); break;
            case MpValue::DOUBLE: write_double(v.d); break;
            case MpValue::STR:    write_str(v.s); break;
            case MpValue::BIN:    write_bin(v.s); break;
            case MpValue::ARRAY:
                write_array_header(v.arr.size());
                for (size_t k = 0; k < v.arr.size(); ++k) write_value(v.arr[k]);
                break;
            case MpValue::MAP:
                write_map_header(v.map.size());
                for (size_t k = 0; k < v.map.size(); ++k) {
                    write_value(v.map[k].first);
                    write_value(v.map[k].second);
                }
                break;
        }
    }

    std::string str() const {
        return std::string((const char*)(buf.empty() ? (const uint8_t*)"" : &buf[0]), buf.size());
    }
};

inline std::string mp_pack(const MpValue& v) {
    MpWriter w;
    w.write_value(v);
    return w.str();
}

// ---------------------------------------------------------------- 读取器
//
// 与 Python/msgpack 的差异说明：本工程已有 Python/py_tooldelta_ai_resp.h 的
// MsgPackReader，但它只提供 skip()/read_array_len() 等「按需跳过」原语，没有
// 「读成值树」的能力；RPC 分发需要对整个载荷解析后**重打包**（GetStartType 要
// 改 resp[1][0] 再原样发回），因此这里给出完整的读值实现。两者互不干扰。
class MpReader {
public:
    // 与 MsgPackReader::kMaxMsgpackDepth 同口径：载荷由服务端下发（不可信），
    // 无深度上限时 ~2 万字节的 0x91 嵌套链即可打爆 1MB 栈。
    static constexpr uint32_t kMaxDepth = 64;

    MpReader(const uint8_t* d, size_t l) : data_(d), len_(l), pos_(0), err_(false) {}
    MpReader(const std::string& s)
        : data_((const uint8_t*)(s.empty() ? (const char*)"" : s.data())), len_(s.size()), pos_(0), err_(false) {}

    bool ok() const { return !err_; }
    bool eof() const { return pos_ >= len_; }
    size_t pos() const { return pos_; }

    bool read_value(MpValue& out) { return read_value(out, 0); }

private:
    const uint8_t* data_;
    size_t len_;
    size_t pos_;
    bool err_;

    uint8_t u8() {
        if (pos_ >= len_) { err_ = true; return 0; }
        return data_[pos_++];
    }
    uint64_t be(size_t n) {
        uint64_t v = 0;
        for (size_t k = 0; k < n; ++k) v = (v << 8) | (uint64_t)u8();
        return v;
    }
    bool take(size_t n, std::string& out) {
        // 用减法比较，避免 pos_ + n 在 32 位 size_t 上回绕后绕过边界检查。
        if (n > len_ - pos_) { err_ = true; pos_ = len_; return false; }
        out.assign((const char*)(data_ + pos_), n);
        pos_ += n;
        return true;
    }

    bool read_value(MpValue& out, uint32_t depth) {
        if (err_) return false;
        if (depth > kMaxDepth) { err_ = true; return false; }
        if (pos_ >= len_) { err_ = true; return false; }

        const uint8_t b = data_[pos_];

        // positive fixint
        if (b <= 0x7F) { pos_++; out = MpValue::make_int((int64_t)b); return true; }
        // fixmap
        if ((b & 0xF0) == 0x80) { pos_++; return read_map_body(out, b & 0x0F, depth); }
        // fixarray
        if ((b & 0xF0) == 0x90) { pos_++; return read_arr_body(out, b & 0x0F, depth); }
        // fixstr / fixraw
        if ((b & 0xE0) == 0xA0) {
            pos_++;
            std::string s;
            if (!take(b & 0x1F, s)) return false;
            out = MpMakeStrOrBin(s);   // 非 UTF-8 时退化为 bytes，见 MpMakeStrOrBin 说明
            return true;
        }
        // negative fixint
        if (b >= 0xE0) { pos_++; out = MpValue::make_int((int64_t)(int8_t)b); return true; }

        switch (b) {
            case 0xC0: pos_++; out = MpValue::make_nil(); return true;
            case 0xC2: pos_++; out = MpValue::make_bool(false); return true;
            case 0xC3: pos_++; out = MpValue::make_bool(true); return true;
            case 0xC4: case 0xC5: case 0xC6: {
                pos_++;
                const size_t n = (b == 0xC4) ? 1 : (b == 0xC5) ? 2 : 4;
                const uint64_t len = be(n);
                std::string s;
                if (!take((size_t)len, s)) return false;
                out = MpValue::make_bin(s);
                return true;
            }
            case 0xCA: { pos_++; uint32_t bits = (uint32_t)be(4); float f; std::memcpy(&f, &bits, 4); out.type = MpValue::DOUBLE; out.d = f; return true; }
            case 0xCB: { pos_++; uint64_t bits = be(8); double dv; std::memcpy(&dv, &bits, 8); out.type = MpValue::DOUBLE; out.d = dv; return true; }
            case 0xCC: { pos_++; out = MpValue::make_int((int64_t)be(1)); return true; }
            case 0xCD: { pos_++; out = MpValue::make_int((int64_t)be(2)); return true; }
            case 0xCE: { pos_++; out = MpValue::make_int((int64_t)be(4)); return true; }
            case 0xCF: { pos_++; out = MpValue::make_int((int64_t)be(8)); return true; }
            case 0xD0: { pos_++; out = MpValue::make_int((int64_t)(int8_t)be(1)); return true; }
            case 0xD1: { pos_++; out = MpValue::make_int((int64_t)(int16_t)be(2)); return true; }
            case 0xD2: { pos_++; out = MpValue::make_int((int64_t)(int32_t)be(4)); return true; }
            case 0xD3: { pos_++; out = MpValue::make_int((int64_t)be(8)); return true; }
            case 0xD9: case 0xDA: case 0xDB: {
                pos_++;
                const size_t n = (b == 0xD9) ? 1 : (b == 0xDA) ? 2 : 4;
                const uint64_t len = be(n);
                std::string s;
                if (!take((size_t)len, s)) return false;
                out = MpMakeStrOrBin(s);   // 真身 _unpack_str：非 UTF-8 时退化为 bytes(bin)
                return true;
            }
            case 0xDC: { pos_++; return read_arr_body(out, (uint32_t)be(2), depth); }
            case 0xDD: { pos_++; return read_arr_body(out, (uint32_t)be(4), depth); }
            case 0xDE: { pos_++; return read_map_body(out, (uint32_t)be(2), depth); }
            case 0xDF: { pos_++; return read_map_body(out, (uint32_t)be(4), depth); }
            default:
                // 0xC1 保留码 / 0xC7-0xC9 ext / 0xD4-0xD8 fixext 等本链路用不到
                err_ = true;
                return false;
        }
    }

    bool read_arr_body(MpValue& out, uint32_t n, uint32_t depth) {
        out = MpValue::make_array();
        out.arr.reserve(n < 1024 ? n : 1024);
        for (uint32_t k = 0; k < n; ++k) {
            MpValue item;
            if (!read_value(item, depth + 1)) return false;
            out.arr.push_back(item);
        }
        return true;
    }

    bool read_map_body(MpValue& out, uint32_t n, uint32_t depth) {
        out = MpValue::make_map();
        for (uint32_t k = 0; k < n; ++k) {
            MpValue key, val;
            if (!read_value(key, depth + 1)) return false;
            if (!read_value(val, depth + 1)) return false;
            out.map.push_back(std::make_pair(key, val));
        }
        return true;
    }
};

inline bool mp_unpack(const std::string& data, MpValue& out) {
    MpReader r(data);
    if (!r.read_value(out)) return false;
    // 必须恰好消费完整载荷：尾随字节意味着编码形态不是本模块认识的那一种
    // （例如包了一层前缀），继续按解析结果重打包会静默改写线上格式。
    return r.ok() && r.eof();
}
