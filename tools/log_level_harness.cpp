// ===========================================================================
//  log_level_harness.cpp —— `--logger[=all|error]` 与 `--verbose` 的**端到端**验证
// ---------------------------------------------------------------------------
//  纯逻辑对照（log_level_check.cpp）只能证明 LogLevelLogic 的规则对；它证明
//  不了 Logger 真把规则用在了**每一个输出入口**上。本 harness 直接驱动真实
//  Logger（同源 include + 编译 Logger.cpp / StartupParams.cpp），把覆盖全部
//  入口的日志打出来，由脚本按等级 / VERBOSE 断言「出现 / 不出现」：
//
//      入口                标记              类别
//      ------              ------            ------
//      log 模板            [T]cat-info        LOG_INFO
//      log 模板            [T]cat-warn        LOG_WARN
//      log 模板            [T]cat-error       LOG_ERROR     <- error 等级保留
//      logv                [T]logv-info       LOG_INFO
//      logv                [T]logv-error      LOG_ERROR     <- error 等级保留
//      log_(char*)         [T]logp-warn       LOG_WARN
//      log_(std::string)   [T]logs-info       LOG_INFO
//      LOG 宏（isEnabled） [T]macro-info      LOG_INFO
//      LOG 宏（isEnabled） [T]macro-error     LOG_ERROR     <- error 等级保留
//      log 模板            [T]verbose-dbg     LOG_VERBOSE   <- 仅 --verbose 时输出
//
//  用法：log_level_harness <all|error> [verbose]
//      verbose = "pre"  -> setVerbose(true) 在 initialize() **之前**
//                          （验证 initialize() 重建掩码时会带上该独立维度）
//      verbose = "post" -> setVerbose(true) 在 initialize() **之后**
//      缺省             -> 不开 VERBOSE（默认行为：逐包日志静默）
//  退出码：0 = 正常跑完（判据在脚本侧，用输出文本断言）
// ===========================================================================

#include "Logger.h"

#include <cstdio>
#include <string>

int main(int argc, char** argv) {
    // 总开关：等价于命令行给了 --logger（本 harness 不走 application.cpp 的参数解析，
    // 等级由 argv 直接给，模拟解析收口后写进 Params::logLevel 的状态）。
    Params::logger = true;

    LogLevelLogic::Level lv = LogLevelLogic::Level::All;
    if (argc > 1) {
        if (!LogLevelLogic::ParseLevel(argv[1], lv)) {
            lv = LogLevelLogic::Level::All;
        }
    }

    std::string vmode = (argc > 2) ? argv[2] : "";

    Logger& lg = Logger::getInstance();
    // 复现 --verbose 与 initialize 的两种相对顺序：任一种都必须让 VERBOSE 生效
    // （独立维度不被 initialize 冲掉）；缺省则整体静默。
    if (vmode == "pre") {
        lg.setVerbose(true);       // 先设：initialize() 重建掩码时须回填该位
    }
    lg.initialize();               // 掩码 = LOG_DEFAULT_ENABLED_CATEGORIES（不含 VERBOSE）
    if (vmode == "post") {
        lg.setVerbose(true);       // 后设：直接置位
    }
    lg.setLevel(lv);               // 解析收口处那一步

    lg.log(LOG_INFO,  "[T]cat-info");
    lg.log(LOG_WARN,  "[T]cat-warn");
    lg.log(LOG_ERROR, "[T]cat-error");

    lg.logv(LOG_INFO,  "[T]logv-info %d", 1);
    lg.logv(LOG_ERROR, "[T]logv-error %d", 2);

    char warnBuf[] = "[T]logp-warn";      // char* 重载需要可写缓冲
    lg.log_(warnBuf, LOG_WARN);
    lg.log_(std::string("[T]logs-info"), LOG_INFO);

    LOG(LOG_INFO,  "[T]macro-info");
    LOG(LOG_ERROR, "[T]macro-error");

    // VERBOSE 类别：默认静默；仅 --verbose（pre/post 两种顺序）输出。
    lg.log(LOG_VERBOSE, "[T]verbose-dbg");

    return 0;
}
