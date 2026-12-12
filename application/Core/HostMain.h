#pragma once
//  HostMain —— 宿主 `--do_main <name>` 的 C++ 原生派发表
//  Vector 自己就是宿主：`--do_main <name>` 会在不连游戏的分支里触发同名内核事件
//                                  => PluginManager::ReloadAllPlugins()
//                                  => McpPacker::RunFromCommandLine()

#include <string>
#include <vector>

namespace HostMain {

// 返回 true  = 已由 C++ 处理完毕，调用方不得再把它派发给 Python
// 返回 false = 未由 C++ 接管，调用方按原有逻辑 `engine.trigger(name)`。
//
// `mcp_compile` 需要「处理完就结束进程」：它不再调用 std::exit（那会跳过所有
// 自动对象与静态对象析构），而是把退出码写进 `exit_code`，由调用方从宿主入口
// 正常 return，让析构按 C++ 规则执行。`exit_code` 非空且被赋值时，调用方应在
// 派发返回后立即以该值退出。
//
// argv 为完整命令行（`Params::params` 口径，argv[0] 是程序名）。
bool Dispatch(const std::string& name, const std::vector<std::string>& argv,
              int* exit_code = nullptr);

} // namespace HostMain
