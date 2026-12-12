#pragma once

//  日志等级（--logger[=all|error]）的**纯逻辑层**
//  为什么要有这一层：`--logger` 原本只是「开 / 关」，加等级后变成
//  ⚠ 本层只做**规则**，不碰 Params / 不碰 Logger / 不做 IO / 不打印。
//  ⚠ 日志等级是**类别维度上的裁剪**：本工程没有「info < warn < error」的级别
// （完整说明见 _comment_backup 同名文件）

#include <cstdint>
#include <string>

namespace LogLevelLogic {

// 命令行取值 -> 放行口径。
enum class Level {
    All,        // 全部（默认）
    ErrorOnly,  // 只错误
};

// 「错误」类别在类别掩码里的位。
// ⚠ 必须与 Logger.h 的 `#define LOG_ERROR (1 << 2)` 保持一致 —— 本层刻意
//    **不** include Logger.h（要能零依赖独立对照编译），一致性由
//    tools/_audit_crash.py 的判据 Q3 机械比对两边字面量钉死。
constexpr uint32_t kErrorBit = (1u << 2);

// 命令行取值 -> 等级。
//   合法：all / ALL / All                                  -> Level::All
//         error / ERROR / Error / err / ERR / errors / ERRORS -> Level::ErrorOnly
//   返回 false = 取值非法，out **不写出**（调用方保留默认 All 并告警）。
inline bool ParseLevel(const std::string& value, Level& out) {
    if (value == "all" || value == "ALL" || value == "All") {
        out = Level::All;
        return true;
    }
    if (value == "error" || value == "ERROR" || value == "Error" ||
        value == "err"   || value == "ERR"   ||
        value == "errors" || value == "ERRORS") {
        out = Level::ErrorOnly;
        return true;
    }
    return false;
}

// 该等级下，类别位 category 是否放行。
//   All       -> **恒放行**。注意这里连 category == 0 也放行：必须保持
//                「--logger 不带等级」时的既有行为，新加的闸门绝不能吞掉
//                任何旧输出（哪怕某个调用点传了 0）。
//   ErrorOnly -> 只有 category 含错误位才放行；复合类别（多位相或）含错误位
//                即放行（`LOG(LOG_ERROR | LOG_INFO, ...)` 仍会输出）。
inline bool ShouldEmit(Level lv, uint32_t category) {
    return lv == Level::All || (category & kErrorBit) != 0;
}

// 人类可读名（告警 / 文档输出用）。
inline const char* Describe(Level lv) {
    return lv == Level::All ? "all" : "error";
}

} // namespace LogLevelLogic
