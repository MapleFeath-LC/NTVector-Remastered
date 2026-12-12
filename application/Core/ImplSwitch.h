#pragma once

//  实现通道（--impl=cpp|python）的**纯逻辑层**
//  为什么要有这一层：这个开关决定「启动编排 / 插件生命周期 / 宿主 --do_main」
//  ⚠ 本层只做**规则**，不碰 Params / 不做 IO / 不打印。
// （完整说明见 _comment_backup 同名文件）

#include <string>

namespace ImplSwitchLogic {

// 命令行取值 -> 是否走 C++ 通道。
//   合法取值：cpp / CPP / C++  -> useCpp = true
//             python / Python / py -> useCpp = false
//   返回 false = 取值非法，useCpp 不写出（调用方**保留默认**，不要拿它当真）。
inline bool ParseUseCpp(const std::string& value, bool& useCpp) {
    if (value == "cpp" || value == "CPP" || value == "C++") {
        useCpp = true;
        return true;
    }
    if (value == "python" || value == "Python" || value == "py") {
        useCpp = false;
        return true;
    }
    return false;
}

// 参数解析收口：把「--impl 决定的通道」与「是否给了 --no-extra-callbacks」
// 收敛成两个最终值。**全工程只有这一个地方定义 extra_callbacks 的派生规则。**
//
//   ① impl = Python 覆盖面最大 ⇒ 连额外回调注册一起交回 Python；
//   ② --no-extra-callbacks 只退「额外回调注册」这一层，不动通道；
//   ③ 两者都不给 ⇒ 全 C++（= 改造前的既有默认行为）。
inline void Resolve(bool useCpp, bool noExtraCallbacks,
                    bool& outUseCpp, bool& outExtraCallbacks) {
    outUseCpp = useCpp;
    outExtraCallbacks = useCpp && !noExtraCallbacks;
}

// 是否**仍需加载 Python 真身启动器**（source/init.py，或 vanilla.mcp 里的 init.mcs）。
//
// ⚠ 返回 true = **需要**加载；false = 可以跳过。
// （完整说明见 _comment_backup 同名文件）
inline bool PythonLauncherNeeded(bool useCpp, bool extraCallbacks) {
    return !(useCpp && extraCallbacks);
}

} // namespace ImplSwitchLogic
