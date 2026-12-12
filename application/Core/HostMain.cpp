#include "HostMain.h"

#include <cstdlib>   // std::exit（exit_code 为空时的兜底分支）

#include "Logger.h"
#include "McpPacker.h"
#include "PluginManager.h"
#include "StartupParams.h"      // Params::UseCpp

namespace HostMain {

bool Dispatch(const std::string& name, const std::vector<std::string>& argv,
              int* exit_code) {
    // 实现通道：--impl=python ⇒ 三个宿主命令（reload / mod_reload / mcp_compile）
    // 全部交回 Python 真身路径（调用方 application.cpp 会转而 engine.trigger(name)）。
    // 返回 false 就是「我没接管」的契约，与「名字不认识」走同一条回退，不留中间态。
    if (!Params::UseCpp()) {
        LOG(LOG_INFO, "[HostMain] impl=python; delegating --do_main ",
            name, " to Python");
        return false;
    }

    // 真身 init.py：`engine.register_kernel_event(_on_reload, "reload")`
    //                 `engine.register_kernel_event(_on_reload, "mod_reload")`
    //   `_on_reload` -> `reload_all_plugins()`
    // 两者注册的是**同一个**处理函数，这里也走同一条路径。
    if (name == "reload" || name == "mod_reload") {
        LOG(LOG_INFO, "[HostMain] native reload via --do_main ", name);
        PluginManager::ReloadAllPlugins();
        return true;
    }

    // 真身 init.py：`engine.register(_do_mcp_compile, "mcp_compile")`
    // 真身在该分支末尾 `sys.exit(0 if ok else 1)`，这里保持同一退出语义，
    // 否则进程会落回 WaitForever 永不返回。
    if (name == "mcp_compile") {
        LOG(LOG_INFO, "[HostMain] native mcp_compile");
        const int rc = McpPacker::RunFromCommandLine(argv);
        LOG(LOG_INFO, "[HostMain] mcp_compile exit code: ", rc);
        if (exit_code) {
            // 交回入口正常 return：走完整析构，不再 std::exit 跳过静态析构。
            *exit_code = rc;
            return true;
        }
        // 没有退出码出口时保持旧语义（该分支只有一个调用方，正常不会走到这里）。
        std::exit(rc);
    }

    return false;
}

} // namespace HostMain
