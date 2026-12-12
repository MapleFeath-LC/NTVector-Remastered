#pragma once
#include <string>
#include <iostream>
#include <mutex>
#include <atomic>
#include <chrono>
#include <iomanip>
#include <sstream>
#include <unordered_map>
#include <vector>
#include <map>
#include <ctime>
#include <cstdarg>
#include <cstdio>
#include <thread>

#if defined(_WIN32)
#include <io.h>
#else
#include <unistd.h>
#endif

#include "LogLevelLogic.h"
#include "LogSanitize.h"
#include "StartupParams.h"
#include "platform/PlatformCompat.h"
// 日志类别定义
#define LOG_INFO       (1 << 0)
#define LOG_WARN       (1 << 1)
#define LOG_ERROR      (1 << 2)
#define LOG_PLATFORM   (1 << 3)
#define LOG_ENTITY     (1 << 4)
#define LOG_DATABASE   (1 << 5)
#define LOG_GUI        (1 << 6)
#define LOG_SYSTEM     (1 << 7)
#define LOG_NETWORK    (1 << 8)
#define LOG_RENDER     (1 << 9)
#define LOG_MEMORY     (1 << 10)
#define LOG_ANIMATION  (1 << 11)
#define LOG_INPUT      (1 << 12)
#define LOG_LEVEL      (1 << 13)
#define LOG_SERVER     (1 << 14)
#define LOG_DLC        (1 << 15)
#define LOG_PHYSICS    (1 << 16)
#define LOG_FILE       (1 << 17)
#define LOG_STORAGE    (1 << 18)
#define LOG_REALMS     (1 << 19)
#define LOG_REALMSAPI  (1 << 20)
#define LOG_XBOXLIVE   (1 << 21)
#define LOG_USERMANAGER (1 << 22)
#define LOG_XSAPI      (1 << 23)
#define LOG_PERF       (1 << 24)
#define LOG_BLOCKS     (1 << 25)
#define LOG_TELEMETRY  (1 << 26)
#define LOG_RAKNET     (1 << 27)
#define LOG_SOUND      (1 << 28)
#define LOG_SCRIPTING  (1 << 29)
#define LOG_ITEMS      (1 << 30)
#define LOG_EDITOR     (1 << 31)

// LOG_VERBOSE —— 高频/逐包/逐事件的详细日志类别
// 复用未被使用的 LOG_PERF 位，语义为「仅排障时开启」，**默认关闭**。
// LOG 宏在参数求值前短路，关闭状态下调用点开销归零。
#define LOG_VERBOSE    LOG_PERF

// LOG_DEFAULT_ENABLED_CATEGORIES —— initialize() 的默认掩码
// 必须把 LOG_VERBOSE 排除在默认掩码外，否则「仅排障时开启」的语义不成立
//（LOG 宏的短路依赖类别关闭才能省掉参数拼接与日志构造）。
// 需要排障时：加启动参数 --verbose（解析收口处 Logger::getInstance().setVerbose(true)）。
#define LOG_DEFAULT_ENABLED_CATEGORIES  (0xFFFFFFFFu & ~((uint32_t)LOG_VERBOSE))

// ANSI 颜色
namespace ConsoleColor {
    // 重置
    const std::string RESET = "\033[0m";

    // 前景色（暗色）
    const std::string BLACK = "\033[30m";
    const std::string RED = "\033[31m";
    const std::string GREEN = "\033[32m";
    const std::string YELLOW = "\033[33m";
    const std::string BLUE = "\033[34m";
    const std::string MAGENTA = "\033[35m";
    const std::string CYAN = "\033[36m";
    const std::string WHITE = "\033[37m";

    // 前景色（亮色）
    const std::string BRIGHT_BLACK = "\033[90m";
    const std::string BRIGHT_RED = "\033[91m";
    const std::string BRIGHT_GREEN = "\033[92m";
    const std::string BRIGHT_YELLOW = "\033[93m";
    const std::string BRIGHT_BLUE = "\033[94m";
    const std::string BRIGHT_MAGENTA = "\033[95m";
    const std::string BRIGHT_CYAN = "\033[96m";
    const std::string BRIGHT_WHITE = "\033[97m";

    // 背景色
    const std::string BG_BLACK = "\033[40m";
    const std::string BG_RED = "\033[41m";
    const std::string BG_GREEN = "\033[42m";
    const std::string BG_YELLOW = "\033[43m";
    const std::string BG_BLUE = "\033[44m";
    const std::string BG_MAGENTA = "\033[45m";
    const std::string BG_CYAN = "\033[46m";
    const std::string BG_WHITE = "\033[47m";

    // 格式
    const std::string BOLD = "\033[1m";
    const std::string DIM = "\033[2m";
    const std::string ITALIC = "\033[3m";
    const std::string UNDERLINE = "\033[4m";
    const std::string BLINK = "\033[5m";
    const std::string REVERSE = "\033[7m";
    const std::string HIDDEN = "\033[8m";
}

class Logger {
public:
    static Logger& getInstance();

    // stdout 是否连着终端。非终端（启动器重定向到 program.log）时**不输出 ANSI 颜色**：
    // 转义序列只有终端会解释，写进文件就是 `ESC[97m` 这样的裸字节，既污染日志又白占体积。
    // 探针只做一次并缓存（用函数内 static，C++11 起初始化线程安全）；
    // 结果随后被复制进 bool 成员，热路径只读一个 bool，无每次系统调用。
    static bool colorEnabled() {
        static const bool cached = []() {
#if defined(_WIN32)
            return _isatty(_fileno(stdout)) != 0;
#else
            return isatty(STDOUT_FILENO) != 0;
#endif
        }();
        return cached;
    }

    // ⚠ 默认掩码 = LOG_DEFAULT_ENABLED_CATEGORIES（**不含** LOG_VERBOSE）。
    //   曾误用裸 0xFFFFFFFF ⇒ 把本应「默认关闭」的 VERBOSE 类别又打开
    void initialize(uint32_t enabledCategories = LOG_DEFAULT_ENABLED_CATEGORIES);
    void setCategoryColor(uint32_t category, const std::string& color);
    void enableCategory(uint32_t category);
    void disableCategory(uint32_t category);

    // 日志等级（--logger[=all|error]）。唯一权威是 Params::logLevel，解析收口处灌进来。
    // ⚠ 与 enabledCategories_ 是**两个独立维度**：initialize() 只重置类别掩码，
    //   不碰这里 —— 否则 application.cpp 里那几处 initialize() 会把 --logger=error 冲掉。
    void setLevel(LogLevelLogic::Level lv) noexcept {
        errorOnly_.store(lv == LogLevelLogic::Level::ErrorOnly, std::memory_order_relaxed);
    }

    // VERBOSE（逐包/高频诊断）类别开关（--verbose）。**独立维度**（与 setLevel 同款）：
    //   initialize() 只重置类别掩码，而重建掩码时会带上本开关的状态 ⇒ 不会被冲掉。
    //   唯一权威是 Params::logVerbose（解析收口处灌入）；别处不要再直接改这一位。
    void setVerbose(bool on) noexcept {
        verboseEnabled_.store(on, std::memory_order_relaxed);
        if (on) {
            enabledCategories_.fetch_or((uint32_t)LOG_VERBOSE, std::memory_order_relaxed);
        } else {
            enabledCategories_.fetch_and(~(uint32_t)LOG_VERBOSE, std::memory_order_relaxed);
        }
    }
    bool verboseEnabled() const noexcept {
        return verboseEnabled_.load(std::memory_order_relaxed);
    }

    // 等级闸门：该类别在当前等级下是否放行。
    //   All       ⇒ 恒真（保持加等级之前的输出逐字节不变，连 category==0 也不吞）；
    //   ErrorOnly ⇒ 只放行错误类别。
    // 规则本身在 Core/LogLevelLogic.h 的 ShouldEmit（单一权威），此处只做一次 load。
    bool levelAllows(uint32_t category) const noexcept {
        return LogLevelLogic::ShouldEmit(
            errorOnly_.load(std::memory_order_relaxed)
                ? LogLevelLogic::Level::ErrorOnly
                : LogLevelLogic::Level::All,
            category);
    }

    // 类别是否启用：内联快速检查，供调用方在构造日志参数前短路
    // 避免如 engine.cpp 中 std::string() + ... 的无谓拼接在类别关闭时仍执行
    // ⚠ 同时过**等级**闸门 —— LOG 宏走这里短路，等级因此对全项目宏调用点自动生效。
    bool isEnabled(uint32_t category) const noexcept {
        return (category & enabledCategories_.load(std::memory_order_relaxed)) != 0
            && levelAllows(category);
    }

    template<typename... Args>
    void log(uint32_t category, const Args&... args) {
        if (Params::logger) {
            if (!(category & enabledCategories_)) return;
            // 等级闸门：--logger=error 时只放行错误类别（规则见 LogLevelLogic::ShouldEmit）。
            // 必须早于下面的参数格式化 —— 与类别闸门同理，省掉被裁掉那些日志的整段构造。
            if (!levelAllows(category)) return;

            // 时间计算 / 类别名查找 / 参数格式化全部在锁外完成：这些步骤不触碰共享状态 ——
            // categoryNames_ / categoryColors_ 只在构造期（getInstance 的 static 初始化，
            // C++11 起线程安全）写入，setCategoryColor 必须在任何日志线程启动前调用；
            // enabledCategories_ 本身是 atomic。原实现把整段都放在锁内，多线程并发日志时
            // 等于把 localtime_s/strftime/snprintf/ostringstream 逐次串行化。
            // 锁只保护最后「整行写出」这一步（含 '\n'，否则两行日志会被别的线程切开）。
            auto now = std::chrono::system_clock::now();
            auto now_time = std::chrono::system_clock::to_time_t(now);
            auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                now.time_since_epoch()) % 1000;

            // 日期时间前缀按「秒」缓存（见 tlsTimePrefix）：localtime + strftime
            // 带 locale 查询，是每行日志最贵的固定开销；同一秒内复用同一段文本。
            const char* timePrefix = tlsTimePrefix(now_time);

            // 类别名直接从 unordered_map 取 c_str()，避免 getCategoryName 返回 std::string 拷贝
            const char* catName = "UNKNOWN";
            auto nameIt = categoryNames_.find(category);
            if (nameIt != categoryNames_.end()) {
                catName = nameIt->second.c_str();
            }

            // 毫秒 + 类别名 后缀直接写入栈缓冲区
            char suffix[96];
            std::snprintf(suffix, sizeof(suffix),
                ".%03d %s ", static_cast<int>(now_ms.count()), catName);

            // 复用线程本地流：每条日志新建一个 ostringstream 都要做一次
            // locale/虚表初始化并分配底层缓冲；插件高频打印时这段开销占比明显。
            // 用非模板静态成员持有（全项目只有一份 TLS 实例）——若在 log 模板里
            // 直接写 thread_local，会按「每个实例化」各建一份，反而膨胀。
            std::ostringstream& oss = tlsLogStream();
            oss.clear();    // 清掉上一次可能残留的 failbit 等流状态
            oss.str("");    // 清内容，保留已分配的容量

            // 前景色（仅在 stdout 是终端时写入，见 colorEnabled）
            if (colorEnabled_) {
                auto it = categoryColors_.find(category);
                if (it != categoryColors_.end()) {
                    oss << it->second;
                }
            }

            // 时间前缀 + 类别 + 线程ID + PID + ]
            oss << timePrefix << suffix
                << std::this_thread::get_id() << " " << PLATFORM_GETPID() << "]";

            // 日志参数展开
            using expander = int[];
            (void)expander {
                0, (void(oss << args), 0)...
            };

            // 重置颜色
            if (colorEnabled_) {
                oss << ConsoleColor::RESET;
            }

            // 用 oss.str() 写入 cout（oss.rdbuf() 无效：ostringstream 的 stringbuf in 不友好，
            // sgetc() 返回 EOF 会提前退出）。
            // 用 '\n' 而非 std::endl：endl 每行强制 flush，高频日志下等于每行一次系统调用。
            // 仅 ERROR 级别立即落盘（便于崩溃时保留现场）。
            std::string line = oss.str();
            // 终端转义注入加固：参数里若带不可信串（玩家名/聊天/服务端下发），
            // OSC/CSI 可改写终端标题、清屏甚至伪造日志行；此处只保留 SGR 颜色。
            LogSanitize::SanitizeInPlace(line);

            {
                std::lock_guard<std::mutex> lock(mutex_);
                std::cout << line << '\n';
                if (category == LOG_ERROR) {
                    std::cout.flush();
                }
            }
        }
    }
    void logv(uint32_t category, const char* format, ...);

    // log_ 的两个重载语义不同（一个输出裸串，一个加「NO LOG FILE! - 」前缀），调用方按需选择。
    // 两者都必须加锁，否则与 log() 并发会撕裂控制台转义序列、输出交错乱码。
    //
    // 【为什么接 const char*】本重载只读入参（内部复制成 std::string 再 sanitize），
    // 从不写回。原签名是 `char*`，于是 8 处传字符串字面量的调用点（Network/ConnectInstance.cpp
    // 590/605/615/623、Network/raknet_wrapper.cpp 275/286/293/300）在 C++20 下是
    // ill-formed（ISO C++ forbids converting a string constant to 'char*'）；MSVC 只在
    // /Zc:strictStrings- 缺省宽容模式下放过，换 GCC/Clang 直接报 -Wwrite-strings，
    // 移植时必然要改调用点。这里收成 const char*，char* 实参隐式转换，调用点无需改动。
    void log_(const char* logger, uint32_t category = LOG_INFO) {
        if (!Params::logger) return;
        // 等级闸门（同上）。log_ 的 category 原本只用于上色，加等级后它同时是过滤依据。
        if (!levelAllows(category)) return;
        std::lock_guard<std::mutex> lock(mutex_);

        // 裸串可能来自不可信来源（含 C 字符串路径），输出前同样做终端转义加固。
        std::string text = logger;
        LogSanitize::SanitizeInPlace(text);

        if (colorEnabled_) {
            auto it = categoryColors_.find(category);
            if (it != categoryColors_.end()) {
                std::cout << it->second;
            }
        }
        std::cout << text;
        if (colorEnabled_) {
            std::cout << ConsoleColor::RESET;
        }
        std::cout << '\n';
    }
    void log_(const std::string& logger, uint32_t category = LOG_INFO) {
        if (!Params::logger) return;
        // 等级闸门（同上）。
        if (!levelAllows(category)) return;
        std::lock_guard<std::mutex> lock(mutex_);

        // 同上：string 重载在锁内复制后 sanitize，前缀与换行保持原样。
        std::string text = logger;
        LogSanitize::SanitizeInPlace(text);

        if (colorEnabled_) {
            auto it = categoryColors_.find(category);
            if (it != categoryColors_.end()) {
                std::cout << it->second;
            }
        }
        std::cout << "NO LOG FILE! - " << text;
        if (colorEnabled_) {
            std::cout << ConsoleColor::RESET;
        }
        std::cout << '\n';
    }

private:
    Logger();
    ~Logger() = default;

    // 线程本地格式化流：见 log() 里的使用说明。定义在类内 ⇒ 隐式 inline，
    // 全项目共享同一个函数级 TLS 实例（每个线程一份，容量随最大日志行增长后复用）。
    static std::ostringstream& tlsLogStream() {
        static thread_local std::ostringstream s;
        return s;
    }

    // 线程本地「秒级」日期前缀缓存。放在非模板静态成员函数里 ⇒ 全项目只有一份
    // TLS 实例；若写在 log 模板内部，会按每个实例化各建一份。
    // 返回值指向 cache.prefix，调用方只在本次日志行内使用（同一线程同一秒复用）。
    static const char* tlsTimePrefix(std::time_t now_time) {
        struct Cache {
            std::time_t second = static_cast<std::time_t>(-1);
            char        prefix[32] = {0};
        };
        static thread_local Cache cache;
        if (cache.second != now_time) {
            std::tm time_info;
#ifdef _WIN32
            localtime_s(&time_info, &now_time);
#else
            localtime_r(&now_time, &time_info);
#endif
            std::strftime(cache.prefix, sizeof(cache.prefix),
                "[%Y-%m-%d %H:%M:%S", &time_info);
            cache.second = now_time;
        }
        return cache.prefix;
    }

    std::string getCategoryName(uint32_t category) const;

    // enabledCategories_ 被 isEnabled() 在无锁路径读取，而 enable/disableCategory 持锁写入。
    // 改为 std::atomic<uint32_t> 后读写不再构成数据竞争（NDEBUG 下与普通 32 位对齐读写同价）。
    std::atomic<uint32_t> enabledCategories_;
    // 等级闸门状态：false = All（默认，全放行），true = ErrorOnly（只错误）。
    // 与 enabledCategories_ 同款：levelAllows()/isEnabled() 在无锁路径只读 bool，
    // setLevel() 在解析收口处写入。默认 false ⇒ 不加 --logger 等级时行为逐字节不变。
    std::atomic<bool> errorOnly_{false};
    // VERBOSE 类别开关状态：默认 false（逐包/高频日志静默）。
    // setVerbose() 写；initialize() 重建掩码时读它回填 LOG_VERBOSE 位。
    std::atomic<bool> verboseEnabled_{false};
    // colorEnabled() 的缓存副本：构造函数里取一次，热路径只读 bool（见 colorEnabled 说明）。
    const bool colorEnabled_;
    std::mutex mutex_;
    std::unordered_map<uint32_t, std::string> categoryColors_;
    std::unordered_map<uint32_t, std::string> categoryNames_;
};

// 日志宏函数。短路必须做成**两层**：
//  ① Params::logger —— 总开关。log() 内部虽然也判它，但那只挡得住函数体，
//     挡不住「进入函数之前」的实参求值（`std::string() + ...` 拼接、临时对象构造）；
//  ② isEnabled(category) —— 类别位。同理，必须早于实参求值。
// 默认配置下 Params::logger == false，因此第 ① 层让全项目数百个调用点整体归零开销；
// 即使打开日志，第 ② 层仍让关闭类别（如 LOG_VERBOSE）的调用点保持零开销。
#define LOG(category, ...)                                          \
    do {                                                            \
        if (Params::logger) {                                       \
            Logger& _wb_logger = Logger::getInstance();             \
            if (_wb_logger.isEnabled(category)) {                   \
                _wb_logger.log(category, __VA_ARGS__);              \
            }                                                       \
        }                                                           \
    } while (0)
