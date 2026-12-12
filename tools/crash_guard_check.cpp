// ===========================================================================
//  crash_guard_check.cpp —— `Core/CrashGuard` 的对照实验驱动
// ---------------------------------------------------------------------------
//  被测真身 = application/Core/CrashGuard.{h,cpp}（同源 include + 同源编译，
//  不是拷贝；对照实验用 `-I <mut_dir>` 排在前 + 编译变异后的 .cpp）。
//
//  为什么这个实验必须"真崩"：CrashGuard 的价值就在于「进程倒下时磁盘上得有
//  一份现场」。任何"模拟崩溃"的写法都绕开了真正的信号/SEH 路径 ⇒ 假绿。
//  所以驱动直接制造三种真实致命事件：
//
//    ok      正常退出                        -> 不得产生崩溃记录
//    report  ReportFatal()（调用方上报）      -> 产生 ReportFatal 记录，进程不死
//    throw   未捕获的 C++ 异常逃逸出 main     -> 产生 std::terminate 记录
//    segv    向空指针写入（访问违例/SIGSEGV） -> 产生 native exception / fatal signal 记录
//    none    与 segv 相同但**不安装**守卫     -> 供脚本验证"没装就没有日志"
//
//  用法：crash_guard_check <mode> [log_path]      （log_path 默认 ./crash.log）
//  退出码：0 = 正常退出；非 0 = 已按预期倒下（由脚本判定）
// ===========================================================================

#include "Core/CrashGuard.h"

#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#endif

int main(int argc, char** argv) {
#if defined(_WIN32)
    // 自动化测试不欢迎任何弹窗：关掉「程序已停止工作」的故障框。
    // ⚠ 只影响"无人处置时系统弹不弹框"，不影响 SetUnhandledExceptionFilter 被调用。
    ::SetErrorMode(SEM_NOGPFAULTERRORBOX | SEM_FAILCRITICALERRORS);
#endif

    const std::string mode = (argc > 1) ? argv[1] : "ok";
    const std::string logPath = (argc > 2) ? argv[2] : std::string("crash.log");

    if (mode != "none") {
        CrashGuard::Install(logPath);
        std::printf("installed: %s\n", CrashGuard::LogPath().c_str());
    } else {
        std::printf("not installed (control)\n");
    }
    std::fflush(stdout);

    if (mode == "ok") {
        std::printf("exiting normally\n");
        return 0;
    }

    if (mode == "report") {
        CrashGuard::ReportFatal("crash_guard_check/report",
                                "explicit fatal report from the driver");
        std::printf("ReportFatal returned (process still alive)\n");
        return 0;
    }

    if (mode == "throw") {
        throw std::runtime_error("crash_guard_check: deliberate uncaught exception");
    }

    // segv / none：真的往空地址写。
    std::printf("dereferencing null...\n");
    std::fflush(stdout);
    volatile int* p = nullptr;
    *p = 42;
    std::printf("UNREACHABLE\n");
    return 0;
}
