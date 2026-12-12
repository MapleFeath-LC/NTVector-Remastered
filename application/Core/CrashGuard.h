#pragma once

//  全局崩溃捕获：进程因任何原因倒下（访问违例/未捕获异常/abort/除零/栈溢出）时，
//  在死之前把现场写进 crash.log（Windows 另加 minidump），而不是只刷一行控制台。
//  三层覆盖：① 信号/SEH；② std::terminate（含非 std::exception）；③ ReportFatal()。
//  处理器里只做 open/write/close + 手写整数格式化（异步信号安全：不 malloc、不 printf、
//  不取 Logger 锁 —— 崩溃时 cout 缓冲可能没刷、取锁等于自锁）。
//  依赖：仅标准库 + 平台头，不依赖 Logger / Python。

#include <string>

namespace CrashGuard {

// 安装全局捕获（幂等；重复调用只更新日志路径）。
// logPath 为空 => 默认 "./crash.log"（相对当前工作目录）。
// ⚠ 应在 main 的**第一件事**调用：初始化期的崩溃（缺 DLL、解释器启动失败后解引用）
//   也要能抓到。
void Install(const std::string& logPath = std::string());

// 换日志路径：解析 --crash-log 之后调用（不影响已安装的处理器）。
// 空串忽略。
void SetLogPath(const std::string& logPath);

// 当前崩溃日志路径。
const std::string& LogPath();

// 最近一次崩溃落下的 minidump 路径（Windows 且成功写出时非空）。
const std::string& DumpPath();
bool DumpEnabled();

// 是否允许写 minidump（默认 true）。
// 只影响 Windows 的 .dmp；文本 crash.log 不受影响 —— 磁盘受限或转储耗时
// 不可接受的部署环境可用 --no-crash-dump 关掉。
void SetDumpEnabled(bool enabled);

// 上报一条致命错误：写 crash.log + stderr。
// 供 main 的 catch、以及「发现了无法继续的状态」的业务代码调用。
// ⚠ 本函数**不会**退出进程 —— 由调用方决定 return / std::exit。
void ReportFatal(const char* where, const std::string& detail);

// 记录「当前进行到哪一步」，崩溃时写进 crash.log。
// phase 必须是**静态字符串字面量**（进程生命周期内一直有效），
// 崩溃处理器不允许再分配/构造字符串。
void SetPhase(const char* phase);

} // namespace CrashGuard
