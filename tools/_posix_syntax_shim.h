#pragma once

// ============================================================================
//  _posix_syntax_shim.h —— 仅用于「在 Windows 开发机上对 POSIX 分支做语法验证」
//  的最小声明集。
//
//  ⚠ 性质（如实标注，不夸大）：这是**语法验证用的声明桩**，不是运行时证据。
//    本机开发工具链是 MinGW（`_WIN32` 已定义，但 `<signal.h>` 里没有 POSIX 的
//    `sigaction` / `SA_*` / `SIGBUS`，也没有 `gmtime_r`）。若不补声明，
//    `-fsyntax-only` 会在**这些平台符号**上直接报错并中断，从而完全盖住
//    「我方代码里真正的拼写/类型错误」—— 那种假红会让人误以为校验过了。
//    补上声明后，被校验的是我方代码的名字解析与类型；平台 API 的真实行为
//    仍由 Linux/Termux 构建负责。
//
//  ⚠ 在真正的 POSIX 主机上本文件为空（`#if defined(_WIN32)` 不成立）⇒
//    tools/crash_guard_test.sh 的该步骤在两种主机上都能跑。
// ============================================================================

#if defined(_WIN32)

#  include <time.h>

struct sigaction {
    void (*sa_handler)(int);
    unsigned long sa_mask;
    int sa_flags;
};

#  ifndef SIGBUS
#    define SIGBUS 7
#  endif
#  ifndef SA_RESETHAND
#    define SA_RESETHAND 0x80000000
#  endif
#  ifndef SA_NODEFER
#    define SA_NODEFER 0x40000000
#  endif
#  ifndef SA_RESTART
#    define SA_RESTART 0x10000000
#  endif

static __inline__ void sigemptyset(void* p) { (void)p; }

static __inline__ int sigaction(int sig, const struct sigaction* act,
                                struct sigaction* old) {
    (void)sig; (void)act; (void)old;
    return 0;
}

static __inline__ struct tm* gmtime_r(const time_t* t, struct tm* out) {
    (void)t;
    return out;
}

#endif
