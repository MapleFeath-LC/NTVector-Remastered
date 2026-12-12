#include "pkt_module.h"
#include "Crypto/BitRotate.h"   // bits::load_le32
#include "ErrorPython.h"
#include <cstring>

// ── varint helpers ──────────────────────────────────────────

static int decode_varint(const unsigned char* buf, Py_ssize_t len,
                         Py_ssize_t off, unsigned int* out) {
    unsigned int result = 0;
    int shift = 0;
    while (off < len) {
        unsigned char b = buf[off++];
        result |= (unsigned int)(b & 0x7F) << shift;
        shift += 7;
        if (!(b & 0x80)) {
            *out = result;
            return (int)off;
        }
        if (shift >= 35) break;
    }
    return -1;
}

static int decode_signed_varint(const unsigned char* buf, Py_ssize_t len,
                                Py_ssize_t off, int* out) {
    unsigned int raw;
    int new_off = decode_varint(buf, len, off, &raw);
    if (new_off < 0) return -1;
    // 同上：统一走 bits::zigzag_decode32（原来这里只在 32 位域运算）。
    *out = (int)bits::zigzag_decode32(raw);
    return new_off;
}

static int encode_varint(unsigned int val, unsigned char* out) {
    int n = 0;
    while (val >= 0x80) {
        out[n++] = (unsigned char)(val | 0x80);
        val >>= 7;
    }
    out[n++] = (unsigned char)val;
    return n;
}

// ── 小端读写 helper ─────────────────────────────────────────
// Bedrock 线格式恒为小端。原实现直接 memcpy 到标量、或把标量地址交给
// PyBytes_FromStringAndSize：x86 上等价，但大端主机整字段字节反转（跨平台缺陷）。
// 这里统一按字节组装（同时避开未对齐访问与严格别名）；float/double 走「先按 LE
// 组装位模式、再 memcpy 到浮点」—— 与 BinaryReader::load_le_f32 同一手法。
static inline unsigned short rd_u16(const unsigned char* p) {
    return (unsigned short)((unsigned short)p[0] | ((unsigned short)p[1] << 8));
}
// 同上：收敛到 bits::load_le32。
static inline unsigned int rd_u32(const unsigned char* p) { return bits::load_le32(p); }
static inline unsigned long long rd_u64(const unsigned char* p) {
    return (unsigned long long)rd_u32(p) | ((unsigned long long)rd_u32(p + 4) << 32);
}
static inline float rd_f32(const unsigned char* p) {
    const unsigned int bits = rd_u32(p);
    float f;
    memcpy(&f, &bits, 4);
    return f;
}
static inline double rd_f64(const unsigned char* p) {
    const unsigned long long bits = rd_u64(p);
    double d;
    memcpy(&d, &bits, 8);
    return d;
}
static inline void wr_u16(unsigned char* p, unsigned short v) {
    p[0] = (unsigned char)(v & 0xFF); p[1] = (unsigned char)((v >> 8) & 0xFF);
}
static inline void wr_u32(unsigned char* p, unsigned int v) {
    p[0] = (unsigned char)(v & 0xFF);         p[1] = (unsigned char)((v >> 8) & 0xFF);
    p[2] = (unsigned char)((v >> 16) & 0xFF); p[3] = (unsigned char)((v >> 24) & 0xFF);
}
static inline void wr_u64(unsigned char* p, unsigned long long v) {
    wr_u32(p, (unsigned int)(v & 0xFFFFFFFFull));
    wr_u32(p + 4, (unsigned int)((v >> 32) & 0xFFFFFFFFull));
}
static inline void wr_f32(unsigned char* p, float f) {
    unsigned int bits;
    memcpy(&bits, &f, 4);
    wr_u32(p, bits);
}
static inline void wr_f64(unsigned char* p, double d) {
    unsigned long long bits;
    memcpy(&bits, &d, 8);
    wr_u64(p, bits);
}

// ── bounds check macro ──────────────────────────────────────
// off/need 都来自 Python 侧 int（可达 INT_MAX）：若在 int 域相加，正数回绕成负
// 即可绕过下界检查，data+off 变悬空指针越界读。统一提升到 Py_ssize_t（64 位）
// 再相加——两个 int 之和至多 2^32-2，恒不溢出；need<0（负 count）单独拒绝。
#define CHECK_BOUNDS(off, need, len) do { \
    if ((off) < 0 || (need) < 0 || \
        (Py_ssize_t)(off) + (Py_ssize_t)(need) > (Py_ssize_t)(len)) { \
        SetApiError(ApiPacketError, "pkt: read beyond buffer"); \
        return NULL; \
    } \
} while(0)

// ── read functions ──────────────────────────────────────────
// All return (value, new_offset)

static PyObject* pkt_read_byte(PyObject* self, PyObject* args) {
    const char* data; Py_ssize_t dlen; int off;
    if (!PyArg_ParseTuple(args, "y#i", &data, &dlen, &off)) return NULL;
    CHECK_BOUNDS(off, 1, dlen);
    return Py_BuildValue("(ii)", (unsigned char)data[off], off + 1);
}

static PyObject* pkt_read_bool(PyObject* self, PyObject* args) {
    const char* data; Py_ssize_t dlen; int off;
    if (!PyArg_ParseTuple(args, "y#i", &data, &dlen, &off)) return NULL;
    CHECK_BOUNDS(off, 1, dlen);
    PyObject* val = data[off] ? Py_True : Py_False;
    Py_INCREF(val);
    // "(Oi)" 里的 'O' 会 INCREF val，所以构造成功后必须 DECREF 掉这两个引用之一
    PyObject* res = Py_BuildValue("(Oi)", val, off + 1);
    Py_DECREF(val);
    return res;
}

static PyObject* pkt_read_varint(PyObject* self, PyObject* args) {
    const char* data; Py_ssize_t dlen; int off;
    if (!PyArg_ParseTuple(args, "y#i", &data, &dlen, &off)) return NULL;
    // decode_varint 的循环条件是 `off < len`：负 offset 也能进入循环，随后 data[负]
    // 读的是缓冲区之前的内存（越界读）。CHECK_BOUNDS 涵盖不到这里（varint 长度可变），
    // 所以单独拦一次。
    if (off < 0) { SetApiError(ApiPacketError, "pkt: negative offset"); return NULL; }
    unsigned int val;
    int new_off = decode_varint((const unsigned char*)data, dlen, off, &val);
    if (new_off < 0) {
        SetApiError(ApiPacketError, "pkt: invalid varint");
        return NULL;
    }
    return Py_BuildValue("(Ii)", val, new_off);
}

static PyObject* pkt_read_svarint(PyObject* self, PyObject* args) {
    const char* data; Py_ssize_t dlen; int off;
    if (!PyArg_ParseTuple(args, "y#i", &data, &dlen, &off)) return NULL;
    if (off < 0) { SetApiError(ApiPacketError, "pkt: negative offset"); return NULL; }
    int val;
    int new_off = decode_signed_varint((const unsigned char*)data, dlen, off, &val);
    if (new_off < 0) {
        SetApiError(ApiPacketError, "pkt: invalid signed varint");
        return NULL;
    }
    return Py_BuildValue("(ii)", val, new_off);
}

static PyObject* pkt_read_string(PyObject* self, PyObject* args) {
    const char* data; Py_ssize_t dlen; int off;
    if (!PyArg_ParseTuple(args, "y#i", &data, &dlen, &off)) return NULL;
    if (off < 0) { SetApiError(ApiPacketError, "pkt: negative offset"); return NULL; }
    unsigned int slen;
    int new_off = decode_varint((const unsigned char*)data, dlen, off, &slen);
    if (new_off < 0) {
        SetApiError(ApiPacketError, "pkt: invalid string length varint");
        return NULL;
    }
    CHECK_BOUNDS(new_off, (Py_ssize_t)slen, dlen);
    // MCPE string fields are UTF-8 text: return a proper Py3 str (decoded).
    PyObject* s = PyUnicode_DecodeUTF8(data + new_off, (Py_ssize_t)slen, "surrogateescape");
    if (!s) return NULL;
    // "(Oi)" 的 'O' INCREF s，构造后释放我们持有的新引用
    PyObject* res = Py_BuildValue("(Oi)", s, new_off + (int)slen);
    Py_DECREF(s);
    return res;
}

static PyObject* pkt_read_u16(PyObject* self, PyObject* args) {
    const char* data; Py_ssize_t dlen; int off;
    if (!PyArg_ParseTuple(args, "y#i", &data, &dlen, &off)) return NULL;
    CHECK_BOUNDS(off, 2, dlen);
    const unsigned short val = rd_u16((const unsigned char*)data + off);
    return Py_BuildValue("(Hi)", val, off + 2);
}

static PyObject* pkt_read_u32(PyObject* self, PyObject* args) {
    const char* data; Py_ssize_t dlen; int off;
    if (!PyArg_ParseTuple(args, "y#i", &data, &dlen, &off)) return NULL;
    CHECK_BOUNDS(off, 4, dlen);
    const unsigned int val = rd_u32((const unsigned char*)data + off);
    return Py_BuildValue("(Ii)", val, off + 4);
}

static PyObject* pkt_read_i32(PyObject* self, PyObject* args) {
    const char* data; Py_ssize_t dlen; int off;
    if (!PyArg_ParseTuple(args, "y#i", &data, &dlen, &off)) return NULL;
    CHECK_BOUNDS(off, 4, dlen);
    int val;
    const unsigned int bits = rd_u32((const unsigned char*)data + off);
    memcpy(&val, &bits, 4);
    return Py_BuildValue("(ii)", val, off + 4);
}

static PyObject* pkt_read_u64(PyObject* self, PyObject* args) {
    const char* data; Py_ssize_t dlen; int off;
    if (!PyArg_ParseTuple(args, "y#i", &data, &dlen, &off)) return NULL;
    CHECK_BOUNDS(off, 8, dlen);
    const unsigned long long val = rd_u64((const unsigned char*)data + off);
    return Py_BuildValue("(Ki)", val, off + 8);
}

static PyObject* pkt_read_i64(PyObject* self, PyObject* args) {
    const char* data; Py_ssize_t dlen; int off;
    if (!PyArg_ParseTuple(args, "y#i", &data, &dlen, &off)) return NULL;
    CHECK_BOUNDS(off, 8, dlen);
    long long val;
    const unsigned long long bits = rd_u64((const unsigned char*)data + off);
    memcpy(&val, &bits, 8);
    return Py_BuildValue("(Li)", val, off + 8);
}

static PyObject* pkt_read_f32(PyObject* self, PyObject* args) {
    const char* data; Py_ssize_t dlen; int off;
    if (!PyArg_ParseTuple(args, "y#i", &data, &dlen, &off)) return NULL;
    CHECK_BOUNDS(off, 4, dlen);
    const float val = rd_f32((const unsigned char*)data + off);
    return Py_BuildValue("(fi)", val, off + 4);
}

static PyObject* pkt_read_f64(PyObject* self, PyObject* args) {
    const char* data; Py_ssize_t dlen; int off;
    if (!PyArg_ParseTuple(args, "y#i", &data, &dlen, &off)) return NULL;
    CHECK_BOUNDS(off, 8, dlen);
    const double val = rd_f64((const unsigned char*)data + off);
    return Py_BuildValue("(di)", val, off + 8);
}

static PyObject* pkt_read_bytes(PyObject* self, PyObject* args) {
    const char* data; Py_ssize_t dlen; int off; int count;
    if (!PyArg_ParseTuple(args, "y#ii", &data, &dlen, &off, &count)) return NULL;
    CHECK_BOUNDS(off, count, dlen);
    PyObject* s = PyBytes_FromStringAndSize(data + off, count);
    if (!s) return NULL;
    // "(Oi)" 的 'O' INCREF s，构造后释放我们持有的新引用
    PyObject* res = Py_BuildValue("(Oi)", s, off + count);
    Py_DECREF(s);
    return res;
}

// ── batch unpack ────────────────────────────────────────────
// pkt.unpack("b?vss", data, offset) -> (val1, ..., new_offset)
//   b=byte(u8)  ?=bool  v=varint  V=signed varint  s=string
//   h=u16  H=i16  i=u32  I=i32  q=u64  Q=i64  f=f32  d=f64

static PyObject* pkt_unpack(PyObject* self, PyObject* args) {
    const char* fmt;
    const char* data; Py_ssize_t dlen;
    int off;
    if (!PyArg_ParseTuple(args, "sy#i", &fmt, &data, &dlen, &off)) return NULL;

    const unsigned char* buf = (const unsigned char*)data;
    int fmtlen = (int)strlen(fmt);

    // 负 offset 必须在进入格式循环前拦掉：varint 分支（v/V/s）不走 CHECK_BOUNDS，
    // 而 decode_varint 的 `off < len` 对负数成立 → data[负] 越界读。
    if (off < 0) {
        SetApiError(ApiPacketError, "pkt: negative offset");
        return NULL;
    }

    PyObject* result = PyList_New(0);
    if (!result) return NULL;

    for (int fi = 0; fi < fmtlen; fi++) {
        PyObject* val = NULL;
        switch (fmt[fi]) {
        case 'b': {
            CHECK_BOUNDS(off, 1, dlen);
            val = PyLong_FromLong(buf[off++]);
            break;
        }
        case '?': {
            CHECK_BOUNDS(off, 1, dlen);
            val = buf[off++] ? Py_True : Py_False;
            Py_INCREF(val);
            break;
        }
        case 'v': {
            unsigned int v;
            int n = decode_varint(buf, dlen, off, &v);
            if (n < 0) { Py_DECREF(result); SetApiError(ApiPacketError, "pkt: invalid varint"); return NULL; }
            off = n;
            val = PyLong_FromUnsignedLong(v);
            break;
        }
        case 'V': {
            int v;
            int n = decode_signed_varint(buf, dlen, off, &v);
            if (n < 0) { Py_DECREF(result); SetApiError(ApiPacketError, "pkt: invalid svarint"); return NULL; }
            off = n;
            val = PyLong_FromLong(v);
            break;
        }
        case 's': {
            unsigned int slen;
            int n = decode_varint(buf, dlen, off, &slen);
            // ⚠ 不能在 int 域比较：slen 是 unsigned，若其值 > INT_MAX 则 (int)slen 变负，
            //    `n + (int)slen > dlen` 恒假 ⇒ 边界检查被绕过，随后按 (Py_ssize_t)slen
            //    解码约 2GB ⇒ 越界读崩溃。统一提升到 64 位域比较（与 CHECK_BOUNDS 同口径）。
            if (n < 0 || (long long)n + (long long)slen > (long long)dlen) {
                Py_DECREF(result);
                SetApiError(ApiPacketError, "pkt: invalid string");
                return NULL;
            }
            val = PyUnicode_DecodeUTF8(data + n, (Py_ssize_t)slen, "surrogateescape");
            off = (int)((long long)n + (long long)slen);
            break;
        }
        case 'h': {
            CHECK_BOUNDS(off, 2, dlen);
            val = PyLong_FromLong(rd_u16(buf + off)); off += 2;
            break;
        }
        case 'H': {
            CHECK_BOUNDS(off, 2, dlen);
            const unsigned short bits = rd_u16(buf + off);
            short v; memcpy(&v, &bits, 2);
            val = PyLong_FromLong(v); off += 2;
            break;
        }
        case 'i': {
            CHECK_BOUNDS(off, 4, dlen);
            val = PyLong_FromUnsignedLong(rd_u32(buf + off)); off += 4;
            break;
        }
        case 'I': {
            CHECK_BOUNDS(off, 4, dlen);
            const unsigned int bits = rd_u32(buf + off);
            int v; memcpy(&v, &bits, 4);
            val = PyLong_FromLong(v); off += 4;
            break;
        }
        case 'q': {
            CHECK_BOUNDS(off, 8, dlen);
            val = PyLong_FromUnsignedLongLong(rd_u64(buf + off)); off += 8;
            break;
        }
        case 'Q': {
            CHECK_BOUNDS(off, 8, dlen);
            const unsigned long long bits = rd_u64(buf + off);
            long long v; memcpy(&v, &bits, 8);
            val = PyLong_FromLongLong(v); off += 8;
            break;
        }
        case 'f': {
            CHECK_BOUNDS(off, 4, dlen);
            val = PyFloat_FromDouble(rd_f32(buf + off)); off += 4;
            break;
        }
        case 'd': {
            CHECK_BOUNDS(off, 8, dlen);
            val = PyFloat_FromDouble(rd_f64(buf + off)); off += 8;
            break;
        }
        default: {
            Py_DECREF(result);
            PyErr_Format(ApiPacketError ? ApiPacketError : PyExc_ValueError,
                         "pkt.unpack: unknown format '%c'", fmt[fi]);
            return NULL;
        }
        }
        // val 可能为 NULL（上面任一构造/解码失败分支没有 return 而只是 break 到这里的
        // 都要靠这一处兜住）：Py_DECREF(NULL) 会解引用空指针直接崩进程。
        if (!val) {
            Py_DECREF(result);
            return NULL;    // 失败分支均已设置异常
        }
        // PyList_Append 不窃取引用；失败时先释放 val 再退出，不能继续走到 DECREF(val) 之外的路径。
        if (PyList_Append(result, val) != 0) {
            Py_DECREF(val);
            Py_DECREF(result);
            return NULL;
        }
        Py_DECREF(val);
    }

    // PyList_Append 不窃取引用：内联构造会泄漏（这是 unpack 热路径，每次调用漏一个）
    {
        PyObject* off_obj = PyLong_FromLong(off);
        if (!off_obj) { Py_DECREF(result); return NULL; }
        int arc = PyList_Append(result, off_obj);
        Py_DECREF(off_obj);
        if (arc != 0) { Py_DECREF(result); return NULL; }
    }
    PyObject* tuple = PyList_AsTuple(result);
    Py_DECREF(result);
    return tuple;
}

// ── write functions ─────────────────────────────────────────

static PyObject* pkt_write_byte(PyObject* self, PyObject* args) {
    int val;
    if (!PyArg_ParseTuple(args, "i", &val)) return NULL;
    unsigned char b = (unsigned char)val;
    return PyBytes_FromStringAndSize((const char*)&b, 1);
}

static PyObject* pkt_write_bool(PyObject* self, PyObject* args) {
    PyObject* val;
    if (!PyArg_ParseTuple(args, "O", &val)) return NULL;
    unsigned char b = PyObject_IsTrue(val) ? 1 : 0;
    return PyBytes_FromStringAndSize((const char*)&b, 1);
}

static PyObject* pkt_write_varint(PyObject* self, PyObject* args) {
    unsigned int val;
    if (!PyArg_ParseTuple(args, "I", &val)) return NULL;
    unsigned char buf[5];
    int n = encode_varint(val, buf);
    return PyBytes_FromStringAndSize((const char*)buf, n);
}

// 有符号 varint（zigzag）：与 read_svarint / unpack 的 'V' 互逆。
// 补它是为了让「读得出来的字段都写得回去」——手工构造包时缺这一项只能自己
// 在 Python 里算 zigzag，容易与主机实现（BinaryWriter::storeSVarInt）不一致。
static PyObject* pkt_write_svarint(PyObject* self, PyObject* args) {
    int val;
    if (!PyArg_ParseTuple(args, "i", &val)) return NULL;
    const unsigned int zz = ((unsigned int)val << 1) ^ (unsigned int)(val >> 31);
    unsigned char buf[5];
    int n = encode_varint(zz, buf);
    return PyBytes_FromStringAndSize((const char*)buf, n);
}

static PyObject* pkt_write_string(PyObject* self, PyObject* args) {
    const char* s; Py_ssize_t slen;
    if (!PyArg_ParseTuple(args, "s#", &s, &slen)) return NULL;
    unsigned char lenbuf[5];
    int n = encode_varint((unsigned int)slen, lenbuf);
    PyObject* result = PyBytes_FromStringAndSize((const char*)lenbuf, n);
    if (!result) return NULL;
    PyObject* body = PyBytes_FromStringAndSize(s, slen);
    if (!body) { Py_DECREF(result); return NULL; }
    // PyBytes_ConcatAndDel 失败时会把 result 置 NULL 且不保证设置异常；
    // 这里显式检查并在缺失时补一个 MemoryError，避免 CPython 抛出晦涩的 SystemError。
    PyBytes_ConcatAndDel(&result, body);   // 成功/失败均 DECREF body
    if (!result) {
        if (!PyErr_Occurred()) PyErr_NoMemory();
        return NULL;
    }
    return result;
}

static PyObject* pkt_write_u16(PyObject* self, PyObject* args) {
    int val;
    if (!PyArg_ParseTuple(args, "i", &val)) return NULL;
    unsigned char buf[2];
    wr_u16(buf, (unsigned short)val);
    return PyBytes_FromStringAndSize((const char*)buf, 2);
}

static PyObject* pkt_write_u32(PyObject* self, PyObject* args) {
    unsigned int val;
    if (!PyArg_ParseTuple(args, "I", &val)) return NULL;
    unsigned char buf[4];
    wr_u32(buf, val);
    return PyBytes_FromStringAndSize((const char*)buf, 4);
}

static PyObject* pkt_write_i32(PyObject* self, PyObject* args) {
    int val;
    if (!PyArg_ParseTuple(args, "i", &val)) return NULL;
    unsigned char buf[4];
    unsigned int bits;
    memcpy(&bits, &val, 4);
    wr_u32(buf, bits);
    return PyBytes_FromStringAndSize((const char*)buf, 4);
}

static PyObject* pkt_write_u64(PyObject* self, PyObject* args) {
    unsigned long long val;
    if (!PyArg_ParseTuple(args, "K", &val)) return NULL;
    unsigned char buf[8];
    wr_u64(buf, val);
    return PyBytes_FromStringAndSize((const char*)buf, 8);
}

static PyObject* pkt_write_f32(PyObject* self, PyObject* args) {
    float val;
    if (!PyArg_ParseTuple(args, "f", &val)) return NULL;
    unsigned char buf[4];
    wr_f32(buf, val);
    return PyBytes_FromStringAndSize((const char*)buf, 4);
}

static PyObject* pkt_write_f64(PyObject* self, PyObject* args) {
    double val;
    if (!PyArg_ParseTuple(args, "d", &val)) return NULL;
    unsigned char buf[8];
    wr_f64(buf, val);
    return PyBytes_FromStringAndSize((const char*)buf, 8);
}

// ── batch pack ──────────────────────────────────────────────
// pkt.pack("b?vs", 1, True, 100, "hello") -> bytes
// 格式集与 unpack 完全对称（文件头 :249 的约定）：小写=无符号、大写=有符号
// （h=u16 H=i16 i=u32 I=i32 q=u64 Q=i64）。h/H、i/I、q/Q 写出的字节相同，仍各留
// 一个 case，免得调用方以为某个字母不支持而绕路。

// 取 Python int 的低 64 位位模式（负数按补码），并确认它确实是个整数。
// 原实现直接 PyLong_AsLong / PyLong_AsUnsignedLong 再强转：转换失败时异常留在
// pending 状态却继续返回 bytes ⇒ CPython 抛
// "SystemError: returned a result with an exception set"（pkt.pack("b", "x") 即可复现）。
// 返回 false 表示异常已设置。
static bool pack_int_bits(PyObject* arg, unsigned long long* out) {
    if (!PyLong_Check(arg)) {
        PyErr_Format(PyExc_TypeError, "pkt.pack: integer argument required, got %.200s",
                     Py_TYPE(arg)->tp_name);
        return false;
    }
    int overflow = 0;
    const long long v = PyLong_AsLongLongAndOverflow(arg, &overflow);
    if (v == -1 && PyErr_Occurred()) return false;
    if (overflow == 0) { *out = (unsigned long long)v; return true; }
    // 只有 2^63..2^64-1 这一段是「signed 装不下、u64 装得下」的合法值；
    // 负方向上溢（< -2^63）与超过 2^64-1 一律拒绝，不做静默截断。
    if (overflow > 0) {
        const unsigned long long u = PyLong_AsUnsignedLongLong(arg);
        if (u == (unsigned long long)-1 && PyErr_Occurred()) return false;
        *out = u;
        return true;
    }
    PyErr_SetString(PyExc_OverflowError, "pkt.pack: integer does not fit in 64 bits");
    return false;
}

static PyObject* pkt_pack(PyObject* self, PyObject* args) {
    Py_ssize_t nargs = PyTuple_Size(args);
    if (nargs < 1) {
        PyErr_SetString(PyExc_TypeError, "pkt.pack requires format string");
        return NULL;
    }
    PyObject* fmt_obj = PyTuple_GetItem(args, 0);
    const char* fmt = PyUnicode_AsUTF8(fmt_obj);
    if (!fmt) return NULL;

    int fmtlen = (int)strlen(fmt);
    if (nargs - 1 < fmtlen) {
        PyErr_SetString(PyExc_TypeError, "pkt.pack: not enough arguments for format");
        return NULL;
    }

    PyObject* parts = PyList_New(0);

    for (int fi = 0; fi < fmtlen; fi++) {
        PyObject* arg = PyTuple_GetItem(args, fi + 1);
        PyObject* chunk = NULL;

        switch (fmt[fi]) {
        case 'b': {
            unsigned long long bits;
            if (!pack_int_bits(arg, &bits)) { Py_DECREF(parts); return NULL; }
            unsigned char b = (unsigned char)(bits & 0xFF);
            chunk = PyBytes_FromStringAndSize((const char*)&b, 1);
            break;
        }
        case '?': {
            unsigned char b = PyObject_IsTrue(arg) ? 1 : 0;
            chunk = PyBytes_FromStringAndSize((const char*)&b, 1);
            break;
        }
        case 'v': {
            unsigned long long bits;
            if (!pack_int_bits(arg, &bits)) { Py_DECREF(parts); return NULL; }
            unsigned char buf[5];
            int n = encode_varint((unsigned int)bits, buf);
            chunk = PyBytes_FromStringAndSize((const char*)buf, n);
            break;
        }
        case 'V': {
            // 有符号 varint（zigzag）：与 unpack 的 decode_signed_varint 严格互逆 ——
            // 解码是 (raw>>1) ^ -(raw&1)，编码即 (v<<1) ^ (v>>31)（v 为 32 位有符号）。
            unsigned long long bits;
            if (!pack_int_bits(arg, &bits)) { Py_DECREF(parts); return NULL; }
            const unsigned int v = (unsigned int)bits;
            const unsigned int zz = (v << 1) ^ (unsigned int)((int)v >> 31);
            unsigned char buf[5];
            int n = encode_varint(zz, buf);
            chunk = PyBytes_FromStringAndSize((const char*)buf, n);
            break;
        }
        case 's': {
            // accept a Py3 str (UTF-8) and encode length + utf8 bytes
            Py_ssize_t slen;
            const char* s = PyUnicode_AsUTF8AndSize(arg, &slen);
            if (!s) {
                Py_DECREF(parts); return NULL;
            }
            unsigned char lenbuf[5];
            int n = encode_varint((unsigned int)slen, lenbuf);
            chunk = PyBytes_FromStringAndSize((const char*)lenbuf, n);
            PyBytes_ConcatAndDel(&chunk, PyBytes_FromStringAndSize(s, slen));
            break;
        }
        case 'h':
        case 'H': {          // u16 / i16：字节层面同一串，见 pkt_pack 头注释
            unsigned long long bits;
            if (!pack_int_bits(arg, &bits)) { Py_DECREF(parts); return NULL; }
            unsigned char buf[2];
            wr_u16(buf, (unsigned short)bits);
            chunk = PyBytes_FromStringAndSize((const char*)buf, 2);
            break;
        }
        case 'i':
        case 'I': {          // u32 / i32
            unsigned long long bits;
            if (!pack_int_bits(arg, &bits)) { Py_DECREF(parts); return NULL; }
            unsigned char buf[4];
            wr_u32(buf, (unsigned int)bits);
            chunk = PyBytes_FromStringAndSize((const char*)buf, 4);
            break;
        }
        case 'q':
        case 'Q': {          // u64 / i64（本轮补上：此前只能 unpack 不能 pack）
            unsigned long long bits;
            if (!pack_int_bits(arg, &bits)) { Py_DECREF(parts); return NULL; }
            unsigned char buf[8];
            wr_u64(buf, bits);
            chunk = PyBytes_FromStringAndSize((const char*)buf, 8);
            break;
        }
        case 'f': {
            // PyFloat_AsDouble 接受 int 与 __float__；失败时同样要退出，
            // 否则 pending 异常会变成 SystemError。
            const double d = PyFloat_AsDouble(arg);
            if (d == -1.0 && PyErr_Occurred()) { Py_DECREF(parts); return NULL; }
            unsigned char buf[4];
            wr_f32(buf, (float)d);
            chunk = PyBytes_FromStringAndSize((const char*)buf, 4);
            break;
        }
        case 'd': {
            const double d = PyFloat_AsDouble(arg);
            if (d == -1.0 && PyErr_Occurred()) { Py_DECREF(parts); return NULL; }
            unsigned char buf[8];
            wr_f64(buf, d);
            chunk = PyBytes_FromStringAndSize((const char*)buf, 8);
            break;
        }
        default:
            Py_DECREF(parts);
            PyErr_Format(ApiPacketError ? ApiPacketError : PyExc_ValueError,
                         "pkt.pack: unknown format '%c'", fmt[fi]);
            return NULL;
        }
        // 同 unpack：chunk 可能为 NULL（PyBytes_FromStringAndSize/PyBytes_ConcatAndDel
        // 失败），此时既不能 append 也不能 DECREF。
        if (!chunk) {
            // PyBytes_ConcatAndDel 失败不保证设置异常，补一个 MemoryError
            if (!PyErr_Occurred()) PyErr_NoMemory();
            Py_DECREF(parts);
            return NULL;
        }
        if (PyList_Append(parts, chunk) != 0) {
            Py_DECREF(chunk);
            Py_DECREF(parts);
            return NULL;
        }
        Py_DECREF(chunk);
    }

    PyObject* empty = PyBytes_FromStringAndSize("", 0);
    PyObject* result = _PyBytes_Join(empty, parts);
    Py_DECREF(empty);
    Py_DECREF(parts);
    return result;
}

// ── remaining / length helper ───────────────────────────────

static PyObject* pkt_remaining(PyObject* self, PyObject* args) {
    const char* data; Py_ssize_t dlen; int off;
    if (!PyArg_ParseTuple(args, "y#i", &data, &dlen, &off)) return NULL;
    // 负 offset 时 dlen - off 反而变大，调用方（`remaining <= 0` 判结束）会误以为
    // 还有数据，接着用负偏移调用其它 pkt 函数 → 越界读。按非法参数报错。
    if (off < 0) { SetApiError(ApiPacketError, "pkt: negative offset"); return NULL; }
    return PyLong_FromSsize_t(dlen - off);
}

// ── module def ──────────────────────────────────────────────

static PyMethodDef PktMethods[] = {
    {"read_byte",    pkt_read_byte,    METH_VARARGS, "read_byte(data, off) -> (val, off)"},
    {"read_bool",    pkt_read_bool,    METH_VARARGS, "read_bool(data, off) -> (val, off)"},
    {"read_varint",  pkt_read_varint,  METH_VARARGS, "read_varint(data, off) -> (val, off)"},
    {"read_svarint", pkt_read_svarint, METH_VARARGS, "read_svarint(data, off) -> (val, off)"},
    {"read_string",  pkt_read_string,  METH_VARARGS, "read_string(data, off) -> (str, off)"},
    {"read_u16",     pkt_read_u16,     METH_VARARGS, "read_u16(data, off) -> (val, off)"},
    {"read_u32",     pkt_read_u32,     METH_VARARGS, "read_u32(data, off) -> (val, off)"},
    {"read_i32",     pkt_read_i32,     METH_VARARGS, "read_i32(data, off) -> (val, off)"},
    {"read_u64",     pkt_read_u64,     METH_VARARGS, "read_u64(data, off) -> (val, off)"},
    {"read_i64",     pkt_read_i64,     METH_VARARGS, "read_i64(data, off) -> (val, off)"},
    {"read_f32",     pkt_read_f32,     METH_VARARGS, "read_f32(data, off) -> (val, off)"},
    {"read_f64",     pkt_read_f64,     METH_VARARGS, "read_f64(data, off) -> (val, off)"},
    {"read_bytes",   pkt_read_bytes,   METH_VARARGS, "read_bytes(data, off, count) -> (bytes, off)"},
    {"unpack",       pkt_unpack,       METH_VARARGS, "unpack(fmt, data, off) -> (v1, v2, ..., off)"},
    {"write_byte",   pkt_write_byte,   METH_VARARGS, "write_byte(val) -> bytes"},
    {"write_bool",   pkt_write_bool,   METH_VARARGS, "write_bool(val) -> bytes"},
    {"write_varint", pkt_write_varint, METH_VARARGS, "write_varint(val) -> bytes"},
    {"write_svarint", pkt_write_svarint, METH_VARARGS, "write_svarint(val) -> bytes (zigzag)"},
    {"write_string", pkt_write_string, METH_VARARGS, "write_string(s) -> bytes"},
    {"write_u16",    pkt_write_u16,    METH_VARARGS, "write_u16(val) -> bytes"},
    {"write_u32",    pkt_write_u32,    METH_VARARGS, "write_u32(val) -> bytes"},
    {"write_i32",    pkt_write_i32,    METH_VARARGS, "write_i32(val) -> bytes"},
    {"write_u64",    pkt_write_u64,    METH_VARARGS, "write_u64(val) -> bytes"},
    {"write_f32",    pkt_write_f32,    METH_VARARGS, "write_f32(val) -> bytes"},
    {"write_f64",    pkt_write_f64,    METH_VARARGS, "write_f64(val) -> bytes"},
    {"pack",         pkt_pack,         METH_VARARGS, "pack(fmt, ...) -> bytes"},
    {"remaining",    pkt_remaining,    METH_VARARGS, "remaining(data, off) -> int"},
    {NULL, NULL, 0, NULL}
};

// Module init (Python 3)
static struct PyModuleDef pkt_module = { PyModuleDef_HEAD_INIT, "pkt", NULL, -1, PktMethods };
PyMODINIT_FUNC PyInit_pkt(void) {
    return PyModule_Create(&pkt_module);
}
