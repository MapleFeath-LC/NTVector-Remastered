//  CrashGuard —— 全局崩溃捕获（实现）
//  设计说明见 Core/CrashGuard.h；这里只放实现，注意下面三条纪律：
//
//   1) 信号处理器里**不准**出现 std::string / malloc / printf / 互斥量。
//      只用 open/write/close + 手写整数格式化（SafeBuf）。
//   2) 任何一条写入路径都必须 **先落盘、再决定要不要继续**：崩溃场景下
//      进程随时会被系统收走，缓存里的东西等于没写。
//   3) 重入保护用 std::atomic 的 exchange —— 崩溃处理里再崩一次，直接交回系统，
//      绝不递归（否则会死在信号处理链里、连第一份日志都留不下）。

#include "CrashGuard.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <exception>
#include <string>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#  include <fcntl.h>
#  include <io.h>
#  include <process.h>        // _getpid
#  include <signal.h>         // ::signal / SIGABRT
#  include <sys/stat.h>
#  if defined(__has_include)
#    if __has_include(<dbghelp.h>)
#      define CRASHGUARD_DBGHELP 1
#    endif
#  else
#    define CRASHGUARD_DBGHELP 1
#  endif
#  if defined(CRASHGUARD_DBGHELP)
#    include <dbghelp.h>
#  endif
#  if defined(_MSC_VER)
#    pragma comment(lib, "dbghelp.lib")
#  endif
#else
#  include <csignal>
#  include <signal.h>          // ::signal / ::raise（sigaction 与 SA_* 定义在此）
#  include <fcntl.h>
#  include <sys/stat.h>
#  include <sys/types.h>
#  include <unistd.h>
#  if defined(__has_include)
#    if __has_include(<execinfo.h>)
#      include <execinfo.h>
#      define CRASHGUARD_HAVE_EXECINFO 1
#    endif
#  endif
#endif

#if defined(_WIN32) && !defined(_MSC_VER)
// MSVC 走 windows.h/winnt.h 的声明；MinGW 的等价声明在 dbghelp.h 之外不一定可见，
// 这里按原生签名自备一份（与 winnt.h 完全一致，重复声明合法）。
extern "C" __declspec(dllimport) unsigned short __stdcall RtlCaptureStackBackTrace(
    unsigned long FramesToSkip, unsigned long FramesToCapture,
    void** BackTrace, unsigned long* BackTraceHash);
#endif

namespace {

//  进程级状态
constexpr std::size_t kPathCap = 1024;        // 日志路径上限（含尾部 '\0'）
constexpr std::size_t kFrames  = 62;          // 栈深上限（够看，且不至于拖慢崩溃处理）

std::string       g_logPath  = "crash.log";  // 对外可读的路径（LogPath()）
std::string       g_dumpPath;                 // 最近一次成功写出的 minidump
// 是否允许写 minidump：崩溃处理器里用 relaxed 读即可（只是「写不写」的开关，
// 不与其它数据建立先后关系）；默认 true，--no-crash-dump 才关。
std::atomic<bool> g_dumpWanted{true};
char              g_logPathBuf[kPathCap] = {0};
std::atomic<bool> g_installed{false};
std::atomic<bool> g_inHandler{false};         // 重入保护
// 最近的执行阶段（静态字面量，崩溃处理器只读指针，不构造字符串）。
std::atomic<const char*> g_phase{nullptr};

// crash.log 当前大小：只有文件为空时才写 session 头。旧实现每次启动都追加
// 一段 session start，长跑几十次后文件里全是启动记录，真正崩溃的那段被淹没。
std::size_t LogFileSize() {
#if defined(_WIN32)
    struct _stat64 st;
    if (::_stat64(g_logPathBuf, &st) == 0) return (std::size_t)st.st_size;
#else
    struct stat st;
    if (::stat(g_logPathBuf, &st) == 0) return (std::size_t)st.st_size;
#endif
    return 0;
}

void StorePath(const std::string& p) {
    const std::size_t n = p.size() < (kPathCap - 1) ? p.size() : (kPathCap - 1);
    std::memcpy(g_logPathBuf, p.data(), n);
    g_logPathBuf[n] = '\0';
}

std::string ExeName() {
#if defined(_WIN32)
    char buf[MAX_PATH] = {0};
    if (GetModuleFileNameA(NULL, buf, MAX_PATH) > 0) return std::string(buf);
    return std::string("<unknown>");
#else
    return std::string("<unknown>");
#endif
}

long CurrentPid() {
#if defined(_WIN32)
    return static_cast<long>(::_getpid());
#else
    return static_cast<long>(::getpid());
#endif
}

//  无堆、无锁的写盘原语
int OpenAppendFd() {
#if defined(_WIN32)
    // _O_APPEND：多线程/重复崩溃时各行自成一个完整块，不会互相覆盖。
    return ::_open(g_logPathBuf,
                   _O_WRONLY | _O_APPEND | _O_CREAT | _O_BINARY,
                   _S_IREAD | _S_IWRITE);
#else
    // 0600：crash.log 可能含 token / 账号等敏感信息，同机其他用户不可读写。
    return ::open(g_logPathBuf, O_WRONLY | O_APPEND | O_CREAT, 0600);
#endif
}

void CloseFd(int fd) {
    if (fd < 0) return;
#if defined(_WIN32)
    ::_close(fd);
#else
    ::close(fd);
#endif
}

void WriteAll(int fd, const char* data, std::size_t n) {
    while (n > 0) {
#if defined(_WIN32)
        const int w = ::_write(fd, data, static_cast<unsigned int>(n));
#else
        const ssize_t w = ::write(fd, data, n);
#endif
        if (w <= 0) return;               // 写不动了就算了，别在崩溃路径里重试
        data += static_cast<std::size_t>(w);
        n -= static_cast<std::size_t>(w);
    }
}

// stderr 独立于 std::cout 的缓冲，也不受 Logger 的锁影响 —— 崩溃信息双写。
void WriteStderr(const char* data, std::size_t n) {
#if defined(_WIN32)
    ::_write(2, data, static_cast<unsigned int>(n));
#else
    ::write(2, data, n);
#endif
}

// 崩溃路径统一出口：不取锁、不分配、立即落盘 + 同写 stderr。
void AppendNoLock(const char* data, std::size_t n, bool alsoStderr) {
    const int fd = OpenAppendFd();
    if (fd >= 0) {
        WriteAll(fd, data, n);
        CloseFd(fd);
    }
    if (alsoStderr) WriteStderr(data, n);
}

//  信号上下文专用：栈上缓冲区 + 手写格式化（无 malloc / 无 printf）
struct SafeBuf {
    char*  p;
    std::size_t cap;
    std::size_t n;
    SafeBuf(char* b, std::size_t c) : p(b), cap(c), n(0) {}

    void ch(char c) { if (n + 1 < cap) p[n++] = c; }
    void lit(const char* s) { while (s && *s) ch(*s++); }
    void dec(unsigned long long v) {
        char t[24];
        int k = 0;
        if (v == 0) { ch('0'); return; }
        while (v && k < 24) { t[k++] = static_cast<char>('0' + (v % 10)); v /= 10; }
        while (k > 0) ch(t[--k]);
    }
    void hex(unsigned long long v) {
        lit("0x");
        if (v == 0) { ch('0'); return; }
        char t[20];
        int k = 0;
        while (v && k < 20) {
            const unsigned d = static_cast<unsigned>(v & 0xF);
            t[k++] = static_cast<char>(d < 10 ? ('0' + d) : ('a' + d - 10));
            v >>= 4;
        }
        while (k > 0) ch(t[--k]);
    }
    void end() { p[n < cap ? n : cap - 1] = '\0'; }
};

//  非信号上下文用：带人类可读 UTC 时间的段落头
std::string BuildHeader(const char* reason) {
    char ts[64] = {0};
    const std::time_t t = std::time(nullptr);
    std::tm tm{};
#if defined(_WIN32)
    gmtime_s(&tm, &t);
#else
    gmtime_r(&t, &tm);
#endif
    std::snprintf(ts, sizeof(ts), "%04d-%02d-%02d %02d:%02d:%02d UTC",
                  tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                  tm.tm_hour, tm.tm_min, tm.tm_sec);

    std::string s;
    s += "\n";
    s += "==================== VECTOR CRASH ====================\n";
    s += "time   : "; s += ts;                            s += "\n";
    s += "pid    : "; s += std::to_string(CurrentPid()); s += "\n";
    s += "exe    : "; s += ExeName();                    s += "\n";
    s += "reason : "; s += (reason ? reason : "?");      s += "\n";
    return s;
}

const char* const kTail = "=====================================================\n";

} // namespace

//  平台相关的「致命事件」处理
#if defined(_WIN32)

namespace {

const char* WinExceptionName(DWORD code) {
    switch (code) {
        case EXCEPTION_ACCESS_VIOLATION:       return "ACCESS_VIOLATION（读写非法地址）";
        case EXCEPTION_ARRAY_BOUNDS_EXCEEDED:  return "ARRAY_BOUNDS_EXCEEDED";
        case EXCEPTION_BREAKPOINT:             return "BREAKPOINT";
        case EXCEPTION_DATATYPE_MISALIGNMENT:  return "DATATYPE_MISALIGNMENT";
        case EXCEPTION_FLT_DIVIDE_BY_ZERO:     return "FLT_DIVIDE_BY_ZERO";
        case EXCEPTION_FLT_INVALID_OPERATION:  return "FLT_INVALID_OPERATION";
        case EXCEPTION_FLT_OVERFLOW:           return "FLT_OVERFLOW";
        case EXCEPTION_ILLEGAL_INSTRUCTION:    return "ILLEGAL_INSTRUCTION";
        case EXCEPTION_IN_PAGE_ERROR:          return "IN_PAGE_ERROR";
        case EXCEPTION_INT_DIVIDE_BY_ZERO:     return "INT_DIVIDE_BY_ZERO";
        case EXCEPTION_INT_OVERFLOW:           return "INT_OVERFLOW";
        case EXCEPTION_INVALID_DISPOSITION:    return "INVALID_DISPOSITION";
        case EXCEPTION_PRIV_INSTRUCTION:       return "PRIV_INSTRUCTION";
        case EXCEPTION_STACK_OVERFLOW:         return "STACK_OVERFLOW（栈溢出）";
        default:                               return "UNKNOWN";
    }
}

#if defined(CRASHGUARD_DBGHELP)
// 解析调用栈（只在 Windows 上做 —— DbgHelp 是系统组件，POSIX 端用 execinfo）。
// 说明：这里不是信号上下文，可以正常用 CRT / 字符串 / DbgHelp 的内部锁。
//
// 无 PDB（发布版常见）时 SymFromAddr 会失败 —— 至少把地址归属到
// 「模块名 + RVA」，拿它配合对应的 .pdb 就能在调试器/llvm-symbolizer 里还原到行号。
// 纯 Win32 API（VirtualQuery + GetModuleFileNameA），不需要 DbgHelp。
std::string ModuleRvaOf(DWORD64 addr) {
    MEMORY_BASIC_INFORMATION mbi;
    std::memset(&mbi, 0, sizeof(mbi));
    if (::VirtualQuery(reinterpret_cast<LPCVOID>(addr), &mbi, sizeof(mbi)) == 0) {
        return std::string();
    }
    HMODULE mod = reinterpret_cast<HMODULE>(mbi.AllocationBase);
    if (!mod) return std::string();
    char path[MAX_PATH] = {0};
    if (::GetModuleFileNameA(mod, path, MAX_PATH) == 0) return std::string();
    const char* name = std::strrchr(path, '\\');
    name = name ? (name + 1) : path;
    char out[MAX_PATH + 40];
    std::snprintf(out, sizeof(out), "%s+0x%llx", name,
                  static_cast<unsigned long long>(addr - reinterpret_cast<DWORD64>(mod)));
    return std::string(out);
}

void AppendWindowsStackTrace(std::string& out) {
    HMODULE dbg = LoadLibraryA("dbghelp.dll");
    if (!dbg) {
        out += "  <dbghelp.dll 不可用，栈符号已省略>\n";
        return;
    }

    using SymInitializeFn = BOOL(WINAPI*)(HANDLE, PCSTR, BOOL);
    using SymFromAddrFn   = BOOL(WINAPI*)(HANDLE, DWORD64, PDWORD64, PSYMBOL_INFO);
    using SymGetLineFn    = BOOL(WINAPI*)(HANDLE, DWORD64, PDWORD, PIMAGEHLP_LINE64);
    using SymCleanupFn    = BOOL(WINAPI*)(HANDLE);

    const auto pSymInitialize = reinterpret_cast<SymInitializeFn>(
        reinterpret_cast<void*>(GetProcAddress(dbg, "SymInitialize")));
    const auto pSymFromAddr = reinterpret_cast<SymFromAddrFn>(
        reinterpret_cast<void*>(GetProcAddress(dbg, "SymFromAddr")));
    const auto pSymGetLine = reinterpret_cast<SymGetLineFn>(
        reinterpret_cast<void*>(GetProcAddress(dbg, "SymGetLineFromAddr64")));
    const auto pSymCleanup = reinterpret_cast<SymCleanupFn>(
        reinterpret_cast<void*>(GetProcAddress(dbg, "SymCleanup")));
    if (!pSymInitialize || !pSymFromAddr) {
        out += "  <dbghelp 导出缺失，栈符号已省略>\n";
        FreeLibrary(dbg);
        return;
    }

    const HANDLE proc = GetCurrentProcess();
    const bool symOk = pSymInitialize(proc, NULL, TRUE) != FALSE;

    void* frames[kFrames] = {0};
    const USHORT n = RtlCaptureStackBackTrace(1, static_cast<DWORD>(kFrames), frames, NULL);
    char line[1024];
    for (USHORT i = 0; i < n; ++i) {
        const DWORD64 addr = reinterpret_cast<DWORD64>(frames[i]);
        std::snprintf(line, sizeof(line), "  #%02u %p", static_cast<unsigned>(i),
                      reinterpret_cast<const void*>(frames[i]));
        out += line;
        if (symOk) {
            char buf[sizeof(SYMBOL_INFO) + 512];
            std::memset(buf, 0, sizeof(buf));
            SYMBOL_INFO* sym = reinterpret_cast<SYMBOL_INFO*>(buf);
            sym->SizeOfStruct = sizeof(SYMBOL_INFO);
            sym->MaxNameLen = 511;
            DWORD64 disp = 0;
            const bool named = pSymFromAddr(proc, addr, &disp, sym) != FALSE;
            if (named) {
                std::snprintf(line, sizeof(line), "  %s+0x%llx", sym->Name,
                              static_cast<unsigned long long>(disp));
                out += line;
            } else {
                const std::string mr = ModuleRvaOf(addr);
                if (!mr.empty()) { out += "  "; out += mr; }
            }
            if (named && pSymGetLine) {
                IMAGEHLP_LINE64 li;
                std::memset(&li, 0, sizeof(li));
                li.SizeOfStruct = sizeof(li);
                DWORD ld = 0;
                if (pSymGetLine(proc, addr, &ld, &li) && li.FileName) {
                    std::snprintf(line, sizeof(line), "  (%s:%lu)", li.FileName,
                                  static_cast<unsigned long>(li.LineNumber));
                    out += line;
                }
            }
        }
        out += "\n";
    }
    if (n == 0) out += "  <无可用栈帧>\n";
    if (symOk && pSymCleanup) pSymCleanup(proc);
    FreeLibrary(dbg);
}
#else
void AppendWindowsStackTrace(std::string& out) {
    out += "  <本构建未启用 DbgHelp，栈符号已省略>\n";
}
#endif // CRASHGUARD_DBGHELP

// minidump：Windows 上真正能事后用调试器回放的现场。失败不影响文本日志。
bool WriteMiniDump(EXCEPTION_POINTERS* ep) {
    // 显式关闭转储时直接跳过：crash.log 文本仍会写（两者独立）。
    if (!g_dumpWanted.load(std::memory_order_relaxed)) return false;
    HMODULE dbg = GetModuleHandleA("dbghelp.dll");
    if (!dbg) {
        dbg = LoadLibraryA("dbghelp.dll");
        if (!dbg) return false;
    }
    using MiniDumpWriteDumpFn = BOOL(WINAPI*)(HANDLE, DWORD, HANDLE, MINIDUMP_TYPE,
                                              PMINIDUMP_EXCEPTION_INFORMATION,
                                              PMINIDUMP_USER_STREAM_INFORMATION,
                                              PMINIDUMP_CALLBACK_INFORMATION);
    const auto pWrite = reinterpret_cast<MiniDumpWriteDumpFn>(
        reinterpret_cast<void*>(GetProcAddress(dbg, "MiniDumpWriteDump")));
    if (!pWrite || !ep) return false;

    SYSTEMTIME st;
    GetLocalTime(&st);
    char path[MAX_PATH] = {0};
    std::snprintf(path, sizeof(path), "crash_%lu_%04d%02d%02d_%02d%02d%02d.dmp",
                  static_cast<unsigned long>(GetCurrentProcessId()),
                  st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);

    const HANDLE h = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                                 FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return false;

    MINIDUMP_EXCEPTION_INFORMATION mei;
    mei.ThreadId = GetCurrentThreadId();
    mei.ExceptionPointers = ep;
    mei.ClientPointers = FALSE;

    const MINIDUMP_TYPE type =
        static_cast<MINIDUMP_TYPE>(MiniDumpNormal | MiniDumpWithThreadInfo);
    const BOOL ok = pWrite(GetCurrentProcess(), GetCurrentProcessId(), h, type, &mei, NULL, NULL);
    CloseHandle(h);
    if (ok) g_dumpPath = path;
    return ok != FALSE;
}

LONG WINAPI OnUnhandledException(EXCEPTION_POINTERS* ep) {
    if (g_inHandler.exchange(true)) {
        return EXCEPTION_EXECUTE_HANDLER;   // 重入：立刻交回系统，不再写第二份
    }

    const EXCEPTION_RECORD* rec = (ep && ep->ExceptionRecord) ? ep->ExceptionRecord : nullptr;
    const DWORD code = rec ? rec->ExceptionCode : 0;
    const void* addr = rec ? rec->ExceptionAddress : nullptr;

    std::string s = BuildHeader("native exception (SEH, unhandled)");
    {
        char b[512];
        std::snprintf(b, sizeof(b),
                      "code   : 0x%08lX  %s\naddr   : %p\nthread : %lu\n",
                      static_cast<unsigned long>(code), WinExceptionName(code), addr,
                      static_cast<unsigned long>(GetCurrentThreadId()));
        s += b;
        const char* ph = g_phase.load(std::memory_order_relaxed);
        s += "phase  : "; s += (ph ? ph : "<unknown>"); s += "\n";
        if (code == EXCEPTION_ACCESS_VIOLATION && rec && rec->NumberParameters >= 2) {
            const ULONG_PTR kind = rec->ExceptionInformation[0];
            const ULONG_PTR at = rec->ExceptionInformation[1];
            std::snprintf(b, sizeof(b), "av     : %s at %p\n",
                          kind == 0 ? "READ" : (kind == 1 ? "WRITE" : "EXECUTE"),
                          reinterpret_cast<const void*>(at));
            s += b;
        }
    }

    if (WriteMiniDump(ep)) {
        s += "dump   : "; s += g_dumpPath; s += "\n";
    }
    s += "stack  :\n";
    AppendWindowsStackTrace(s);
    s += kTail;

    AppendNoLock(s.data(), s.size(), true);
    return EXCEPTION_EXECUTE_HANDLER;
}

#if defined(_MSC_VER)
void OnInvalidParameter(const wchar_t* expr, const wchar_t* func,
                        const wchar_t* file, unsigned int line, uintptr_t) {
    if (g_inHandler.exchange(true)) std::_Exit(EXIT_FAILURE);
    char detail[512];
    std::snprintf(detail, sizeof(detail),
                  "CRT invalid parameter (expr=%ls func=%ls file=%ls line=%u)",
                  expr ? expr : L"?", func ? func : L"?", file ? file : L"?", line);
    std::string s = BuildHeader("CRT invalid parameter handler");
    s += "detail : "; s += detail; s += "\n";
    s += kTail;
    AppendNoLock(s.data(), s.size(), true);
    std::_Exit(EXIT_FAILURE);
}

void OnPurecall() {
    if (g_inHandler.exchange(true)) std::_Exit(EXIT_FAILURE);
    std::string s = BuildHeader("pure virtual function call");
    s += "hint   : 对象析构期间被调用了纯虚函数（常见于线程里持有已析构对象）\n";
    s += kTail;
    AppendNoLock(s.data(), s.size(), true);
    std::_Exit(EXIT_FAILURE);
}
#endif // _MSC_VER

void OnAbortSignal(int) {
    if (g_inHandler.exchange(true)) std::_Exit(EXIT_FAILURE);
    std::string s = BuildHeader("abort (SIGABRT)");
    s += "hint   : 常见来源 = assert 失败 / CRT 检查失败 / std::abort()\n";
    const char* ph = g_phase.load(std::memory_order_relaxed);
    s += "phase  : "; s += (ph ? ph : "<unknown>"); s += "\n";
    s += kTail;
    AppendNoLock(s.data(), s.size(), true);
    std::_Exit(EXIT_FAILURE);
}

} // namespace

#else  // -------------------------------------------------------------------
       //  POSIX（Linux / Android / Termux）

namespace {

const char* SignalName(int sig) {
    switch (sig) {
        case SIGSEGV: return "SIGSEGV（段错误 / 非法内存访问）";
        case SIGABRT: return "SIGABRT（abort）";
        case SIGFPE:  return "SIGFPE（算术异常）";
        case SIGILL:  return "SIGILL（非法指令）";
        case SIGBUS:  return "SIGBUS（总线错误 / 对齐）";
        case SIGTERM: return "SIGTERM";
        case SIGINT:  return "SIGINT";
        default:      return "UNKNOWN";
    }
}

// ⚠ 信号上下文：只用 open/write/close + SafeBuf。
//   backtrace()/backtrace_symbols_fd() 内部可能取 dl 锁，理论上有死锁风险，
//   但崩溃现场里它的价值远大于风险 —— 保留，并在日志里注明栈来自该 API。
void OnFatalSignal(int sig) {
    if (g_inHandler.exchange(true)) {           // 重入：默认处置直接终结
        ::signal(sig, SIG_DFL);
        ::raise(sig);
        ::_exit(128 + sig);
    }

    char buf[768];
    SafeBuf b(buf, sizeof(buf));
    b.lit("\n==================== VECTOR CRASH ====================\n");
    b.lit("time   : t=");
    b.dec(static_cast<unsigned long long>(::time(nullptr)));
    b.lit(" (epoch 秒；信号上下文不做时区转换)\n");
    b.lit("pid    : "); b.dec(static_cast<unsigned long long>(CurrentPid())); b.lit("\n");
    b.lit("reason : fatal signal "); b.dec(static_cast<unsigned long long>(sig));
    b.lit("  "); b.lit(SignalName(sig)); b.lit("\n");
    {
        const char* ph = g_phase.load(std::memory_order_relaxed);
        b.lit("phase  : "); b.lit(ph ? ph : "<unknown>"); b.lit("\n");
    }
    b.lit("stack  : (backtrace_symbols_fd)\n");
    b.end();

    const int fd = OpenAppendFd();
    if (fd >= 0) WriteAll(fd, buf, std::strlen(buf));
    WriteStderr(buf, std::strlen(buf));

#if defined(CRASHGUARD_HAVE_EXECINFO)
    void* frames[kFrames] = {0};
    const int n = backtrace(frames, static_cast<int>(kFrames));
    if (fd >= 0 && n > 0) backtrace_symbols_fd(frames, n, fd);
#endif

    if (fd >= 0) {
        const char* tail = kTail;
        WriteAll(fd, tail, std::strlen(tail));
    }
    CloseFd(fd);

    // 恢复默认处置并**原样重发**：退出码/信号语义与不装处理器时一致，
    // 上层脚本（或父进程）仍能靠 128+sig / core dumped 判定这是崩溃。
    ::signal(sig, SIG_DFL);
    ::raise(sig);
    ::_exit(128 + sig);
}

} // namespace

#endif

//  跨平台：std::terminate（任何线程逃逸出的 C++ 异常都落到这里）
namespace {

void OnTerminate() {
    if (g_inHandler.exchange(true)) std::_Exit(EXIT_FAILURE);

    std::string s = BuildHeader("std::terminate（未捕获的 C++ 异常）");
    try {
        const std::exception_ptr eptr = std::current_exception();
        if (eptr) {
            try {
                std::rethrow_exception(eptr);
            } catch (const std::exception& ex) {
                s += "what   : "; s += ex.what(); s += "\n";
            } catch (...) {
                s += "what   : <非 std::exception 派生的异常对象>\n";
            }
        } else {
            s += "what   : <无活动异常 —— terminate() 被直接调用>\n";
        }
    } catch (...) {
        s += "what   : <异常信息获取失败>\n";
    }
    const char* ph = g_phase.load(std::memory_order_relaxed);
    s += "phase  : "; s += (ph ? ph : "<unknown>"); s += "\n";
    s += "hint   : 查最近改动的线程 / 回调入口是否缺 try/catch；\n";
    s += "         本文件同目录的 CrashGuard.h 说明了三层捕获的覆盖范围。\n";
    s += kTail;

    AppendNoLock(s.data(), s.size(), true);
    // 不用 std::abort()：它会再抬一次 SIGABRT，多走一圈信号处理链。
    std::_Exit(EXIT_FAILURE);
}

} // namespace

//  对外 API
namespace CrashGuard {

void SetLogPath(const std::string& logPath) {
    if (logPath.empty()) return;
    g_logPath = logPath;
    StorePath(g_logPath);
}

const std::string& LogPath() { return g_logPath; }
const std::string& DumpPath() { return g_dumpPath; }
bool DumpEnabled() { return !g_dumpPath.empty(); }

void SetDumpEnabled(bool enabled) {
    g_dumpWanted.store(enabled, std::memory_order_relaxed);
}

void ReportFatal(const char* where, const std::string& detail) {
    std::string s = BuildHeader("ReportFatal（调用方上报的致命错误）");
    s += "where  : "; s += (where ? where : "<unknown>"); s += "\n";
    s += "detail : "; s += detail; s += "\n";
    const char* ph = g_phase.load(std::memory_order_relaxed);
    s += "phase  : "; s += (ph ? ph : "<unknown>"); s += "\n";
    s += "log    : "; s += g_logPath; s += "\n";
    s += kTail;
    AppendNoLock(s.data(), s.size(), true);
}

void SetPhase(const char* phase) {
    g_phase.store(phase, std::memory_order_relaxed);
}

void Install(const std::string& logPath) {
    if (!logPath.empty()) {
        g_logPath = logPath;
    }
    StorePath(g_logPath);

    bool expected = false;
    if (!g_installed.compare_exchange_strong(expected, true)) {
        return;                       // 已安装：只更新了路径
    }

    // 会话头：只在文件为空时写。旧实现每次启动都追加，长跑后 crash.log
    // 全是 session start，真正的崩溃记录反而找不到。
    if (LogFileSize() == 0) {
        std::string s = BuildHeader("session start");
        s += "log    : "; s += g_logPath; s += "\n";
        s += "note   : 本文件只在崩溃时追加内容；文件为空表示自上次清理后未发生崩溃\n";
        s += kTail;
        AppendNoLock(s.data(), s.size(), false);   // 会话头不刷 stderr，免得干扰正常输出
    }

#if defined(_WIN32)
    ::SetUnhandledExceptionFilter(OnUnhandledException);
    std::set_terminate(OnTerminate);
#  if defined(_MSC_VER)
    ::_set_invalid_parameter_handler(OnInvalidParameter);
    ::_set_purecall_handler(OnPurecall);
#  endif
    ::signal(SIGABRT, OnAbortSignal);
#else
    // SA_RESETHAND：进入处理器后处置复位为默认 —— raise() 一定能终结进程，
    // 不会因为处理器返回而在同一线程里反复重入。
    struct sigaction sa;
    std::memset(&sa, 0, sizeof(sa));
    sa.sa_handler = OnFatalSignal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESETHAND | SA_NODEFER;
    const int sigs[] = { SIGSEGV, SIGABRT, SIGFPE, SIGILL, SIGBUS };
    for (int sig : sigs) {
        ::sigaction(sig, &sa, nullptr);
    }
    std::set_terminate(OnTerminate);
#endif
}

} // namespace CrashGuard
