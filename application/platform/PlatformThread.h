#pragma once
// PlatformThread.h —— 跨平台「线程/进程优先级 + 定时器分辨率」抽象。
// 起因：Windows 电源节流会降频后台线程，心跳（PlayerAuthInput）一慢服务端就判卡顿、
// 命令全部无效 ⇒ 线程 ABOVE_NORMAL + 进程 HIGH_PRIORITY_CLASS + timeBeginPeriod(1)
// （15.6ms → 1ms）。这三件事原来散落 9 处 #ifdef，现收成 4 个命名函数。
// Linux/Android：无进程优先级类与定时器分辨率（no-op），优先级走 setpriority；
// 调低 nice 需权限，失败静默忽略（best-effort，绝不改变可用性）。

#ifdef _WIN32
  #include <windows.h>
  #include <mmsystem.h>   // timeBeginPeriod / timeEndPeriod
#else
  #include <sys/resource.h>
  #include <sys/types.h>
#endif

namespace platform {

// POSIX 侧用于「提高优先级」的 nice 值。取 -5：一个保守的「高于普通」档位，
// 不追求实时（SCHED_FIFO 需要 CAP_SYS_NICE，且在共享机器上属于不礼貌做法）。
#ifndef _WIN32
  namespace detail { constexpr int kAboveNormalNice = -5; }
#endif

// 把「当前线程」的调度优先级提到高于普通。
// 对应原来的 `#ifdef _WIN32 SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL)`。
inline void RaiseCurrentThreadPriority() {
#ifdef _WIN32
    ::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
#else
    // best-effort：普通用户通常无权（EPERM），失败即静默退化为默认调度。
    (void)::setpriority(PRIO_PROCESS, 0, detail::kAboveNormalNice);
#endif
}

// 把整个进程的优先级提到「高」。
// 对应原来的 `#ifdef _WIN32 SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS)`。
inline void RaiseProcessPriority() {
#ifdef _WIN32
    ::SetPriorityClass(::GetCurrentProcess(), HIGH_PRIORITY_CLASS);
#else
    // POSIX 无进程级 nice：退化为对当前线程做 best-effort（见文件头说明）。
    (void)::setpriority(PRIO_PROCESS, 0, detail::kAboveNormalNice);
#endif
}

// 把系统定时器分辨率提到 1ms。对应原来的 `#ifdef _WIN32 timeBeginPeriod(1)`。
// POSIX 无需此动作（见文件头），故为 no-op。
inline void RaiseTimerResolution() {
#ifdef _WIN32
    ::timeBeginPeriod(1);
#endif
}

// 与 RaiseTimerResolution() **配对**释放。
// Windows 上必须配对：不配对会让整个进程（含第三方库内部线程）长期停留在
// 1ms 分辨率上，抬高空闲功耗。POSIX 侧同样是 no-op。
inline void RestoreTimerResolution() {
#ifdef _WIN32
    ::timeEndPeriod(1);
#endif
}

}  // namespace platform
