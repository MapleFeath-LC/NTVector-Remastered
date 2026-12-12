// pkt.unpack 的 's'（字符串）分支「整数截断导致越界读」—— 动态对照实验。
//
// 背景（第 72 轮修复）
// -------------------
// 修复前 application/Packets/pkt_module.cpp 的 pkt_unpack 's' 分支写作：
//
//     unsigned int slen;
//     int n = decode_varint(buf, dlen, off, &slen);          // slen 由报文解出，服务端可控
//     if (n < 0 || n + (int)slen > dlen) { ... 拒绝 ... }     // ← 缺陷在这行
//     val = PyUnicode_DecodeUTF8(data + n, (Py_ssize_t)slen, "surrogateescape");
//
// slen 是 unsigned；当报文体声明的长度 > INT_MAX（例如 0x80000000）时，(int)slen
// 变成负数，`n + (int)slen` 随之为负 ⇒ 恒不大于 dlen ⇒ 边界检查被完全绕过，
// 紧接着按 ~2GB 解码 ⇒ 越界读、进程崩溃。
//
// 修复后统一提升到 64 位域：`(long long)n + (long long)slen > (long long)dlen`。
//
// 本实验做什么
// ------------
// 直接编译**真身** Packets/pkt_module.cpp（不拷贝、不重写），用嵌入式 CPython 调
// pkt.unpack。同一个驱动程序编译两份可执行文件：
//
//   new : pkt_module.cpp 真身                       → 必须「干净拒绝」（抛异常）
//   old : 同一份源文件的**修复前形态**（脚本按
//         `/DUSE_OLD_MODULE` 触发，只把 (long long) 还原成 (int)，
//         并把模块改名 pktold）                     → 必须越界读（崩溃/ASAN 报告）
//
// old 分支是**故意**保留缺陷形态，唯一用途是证明「原缺陷真实存在且后果是崩溃」
// —— 没有它，new 的「不崩」无法与「本来就不会崩」区分开。
//
// ⚠ 必须先跑 new、再跑 old：old 会以 ASAN 报告或段错误终止整个进程。
//
// 构建/运行见 tools/pkt_unpack_bounds_test.sh
// 退出码：0 = 全部符合预期；1 = 有偏差。

#include <Python.h>

#include <cstdio>
#include <cstring>
#include <string>

// ErrorPython.h 声明的 7 个 API 异常类型全局，由 application/PythonAPI/ErrorPython.cpp
// 定义（那个 TU 依赖 pybind11，本实验不链接它）。这里给出定义：SetApiError 对 null
// 有 `PyExc_RuntimeError` 兜底，因此 null 不影响「是否抛异常」这一判据。
PyObject* ApiBotError = nullptr;
PyObject* ApiNbtError = nullptr;
PyObject* ApiPacketError = nullptr;
PyObject* ApiConnectionError = nullptr;
PyObject* ApiCryptoError = nullptr;
PyObject* ApiClientError = nullptr;
PyObject* ApiTimeoutError = nullptr;

#if defined(USE_OLD_MODULE)
// 修复前形态的副本（由 .sh 从真身源文件生成）导出的模块入口。
extern "C" PyObject* PyInit_pktold(void);
#define PKT_MODNAME "pktold"
#define PKT_MODINIT PyInit_pktold
#else
extern "C" PyObject* PyInit_pkt(void);
#define PKT_MODNAME "pkt"
#define PKT_MODINIT PyInit_pkt
#endif

static int g_fail = 0;

static void expect(bool cond, const char* name, const char* extra) {
    std::printf("%s %s%s%s\n", cond ? "[PASS]" : "[FAIL]", name,
                (extra && *extra) ? "  << " : "", (extra && *extra) ? extra : "");
    if (!cond) g_fail++;
}

// 运行一段 Python，把 stdout 收集成字符串返回；异常本身不会终止进程。
static std::string run_py(const std::string& src) {
    std::string out;
    PyObject* main_mod = PyImport_AddModule("__main__");   // borrowed
    PyObject* globals = PyModule_GetDict(main_mod);        // borrowed

    // 把 sys.stdout 换成 io.StringIO，便于收集；每次重建，避免跨用例污染。
    // 同时 import 被测模块（PyImport_AppendInittab 只注册到 inittab，仍需显式 import）。
    std::string pre = std::string("import io, sys\nimport ") + PKT_MODNAME + "\n"
        "_buf = io.StringIO()\n"
        "sys.stdout = _buf\n";
    PyRun_SimpleString(pre.c_str());

    PyObject* r = PyRun_String(src.c_str(), Py_file_input, globals, globals);
    if (!r) {
        PyErr_Print();
        out = "<python error>";
    } else {
        Py_DECREF(r);
    }

    PyObject* buf = PyDict_GetItemString(globals, "_buf");  // borrowed
    if (buf) {
        PyObject* v = PyObject_CallMethod(buf, "getvalue", nullptr);
        if (v) {
            const char* s = PyUnicode_AsUTF8(v);
            if (s) out += s;
            Py_DECREF(v);
        }
    }
    // 还原 stdout，避免后续打印被吞
    PyRun_SimpleString("sys.stdout = sys.__stdout__\n");
    return out;
}

static bool contains(const std::string& hay, const char* needle) {
    return hay.find(needle) != std::string::npos;
}

// 「干净拒绝」的判据必须是 pkt 模块自己抛的包错误（SetApiError -> "pkt: ..."），
// 而不是 NameError / SystemError / 其它环境噪声 —— 否则用例会假绿。
static bool rejected_by_pkt(const std::string& out) {
    return contains(out, "REJECTED RuntimeError pkt:");
}

int main(/*int argc, char** argv*/) {
    if (PyImport_AppendInittab(PKT_MODNAME, PKT_MODINIT) < 0) {
        std::printf("[FAIL] PyImport_AppendInittab(%s) 失败\n", PKT_MODNAME);
        return 1;
    }
    Py_Initialize();

#if defined(USE_OLD_MODULE)
    // ---------- 修复前形态：必须越界读 ----------
    // 报文体：varint 长度 = 0x80000000（5 字节 80 80 80 80 08）+ 6 字节真实载荷。
    // 声明 2^31 字节、实际只有 6 字节 —— 修复前的 (int)slen 为负，边界检查被绕过。
    std::string src =
        "data = bytes([0x80,0x80,0x80,0x80,0x08]) + b'ABCDEF'\n"
        "r = pktold.unpack('s', data, 0)\n"
        "print('RETURNED', r)\n";
    std::string out = run_py(src);
    // 走到这里说明**没有**崩 —— 越界读的两种可观测结局（崩溃 / ASAN 报告）都没出现。
    // 若真的解出成功（RETURNED），那就是缺陷坐实。
    expect(contains(out, "RETURNED"),
           "修复前形态：slen=2^31 绕过边界检查并「成功」解出（缺陷坐实）", out.c_str());
    if (!contains(out, "RETURNED") && !contains(out, "REJECTED")) {
        expect(false, "修复前形态：既没崩溃也没解出（结果不可判定）", out.c_str());
    }
#else
    // ---------- 修复后：必须干净拒绝，且不得误伤合法输入 ----------
    {
        std::string src =
            "data = bytes([0x80,0x80,0x80,0x80,0x08]) + b'ABCDEF'\n"
            "try:\n"
            "    r = pkt.unpack('s', data, 0)\n"
            "    print('RETURNED', r)\n"
            "except Exception as e:\n"
            "    print('REJECTED', type(e).__name__, e)\n";
        std::string out = run_py(src);
        expect(rejected_by_pkt(out),
               "slen=2^31（>INT_MAX）必须被拒绝（修复前会按 ~2GB 解码越界）", out.c_str());
        expect(!contains(out, "RETURNED"),
               "slen=2^31 不得被当作合法字符串收下", out.c_str());
    }
    {
        // 常规越界（非恶意）：声明 9 字节、实际 3 字节 —— 修复前后都应拒绝。
        std::string src =
            "data = bytes([0x09]) + b'abc'\n"
            "try:\n"
            "    r = pkt.unpack('s', data, 0)\n"
            "    print('RETURNED', r)\n"
            "except Exception as e:\n"
            "    print('REJECTED', type(e).__name__, e)\n";
        std::string out = run_py(src);
        expect(rejected_by_pkt(out), "声明长度超过实际载荷必须被拒绝", out.c_str());
    }
    {
        // 阳性对照：合法输入必须照常解出，证明守卫没有过度拒绝。
        std::string src =
            "data = bytes([0x03]) + b'abc'\n"
            "r = pkt.unpack('s', data, 0)\n"
            "print('OK', r[0], r[1])\n";
        std::string out = run_py(src);
        expect(contains(out, "OK abc 4"), "合法字符串必须照常解出（守卫不得误伤）", out.c_str());
    }
    {
        // 边界相邻：slen = INT_MAX（2147483647）也必须拒绝（> 实际载荷）。
        std::string src =
            "data = bytes([0xFF,0xFF,0xFF,0xFF,0x07]) + b'ABCDEF'\n"
            "try:\n"
            "    r = pkt.unpack('s', data, 0)\n"
            "    print('RETURNED', r)\n"
            "except Exception as e:\n"
            "    print('REJECTED', type(e).__name__, e)\n";
        std::string out = run_py(src);
        expect(rejected_by_pkt(out), "slen=INT_MAX 必须被拒绝（临界值）", out.c_str());
    }
#endif

    Py_Finalize();
    std::printf("--- %s 结束：FAILED=%d ---\n", PKT_MODNAME, g_fail);
    return g_fail ? 1 : 0;
}
