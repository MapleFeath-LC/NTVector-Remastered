#include "Logger.h"
#include <iostream>

Logger& Logger::getInstance() {
    // ★ 永不析构（故意泄漏）★
    //   退出阶段 main 返回后静态析构顺序与插件 on_uninit 线程无序：实测崩溃栈
    //   engine_unregister -> Logger::log，categoryNames_ 的桶数组指针已被析构清零，
    //   再 find() 就是 READ at 0x248。日志器是进程级基础设施，必须活到最后。
    static Logger* instance = new Logger();
    return *instance;
}

Logger::Logger() : colorEnabled_(colorEnabled()) {
    // 初始化类别名称映射
    categoryNames_ = {
        {LOG_INFO,      "INFO"},
        {LOG_WARN,      "WARN"},
        {LOG_ERROR,     "ERROR"},
        {LOG_PLATFORM,  "PLATFORM"},
        {LOG_ENTITY,    "ENTITY"},
        {LOG_DATABASE,  "DATABASE"},
        {LOG_GUI,       "GUI"},
        {LOG_SYSTEM,    "SYSTEM"},
        {LOG_NETWORK,   "NETWORK"},
        {LOG_RENDER,    "RENDER"},
        {LOG_MEMORY,    "MEMORY"},
        {LOG_ANIMATION, "ANIMATION"},
        {LOG_INPUT,     "INPUT"},
        {LOG_LEVEL,     "LEVEL"},
        {LOG_SERVER,    "SERVER"},
        {LOG_DLC,       "DLC"},
        {LOG_PHYSICS,   "PHYSICS"},
        {LOG_FILE,      "FILE"},
        {LOG_STORAGE,   "STORAGE"},
        {LOG_REALMS,    "REALMS"},
        {LOG_REALMSAPI, "REALMSAPI"},
        {LOG_XBOXLIVE,  "XBOXLIVE"},
        {LOG_USERMANAGER, "USERMANAGER"},
        {LOG_XSAPI,     "XSAPI"},
        {LOG_PERF,      "PERF"},
        {LOG_BLOCKS,    "BLOCKS"},
        {LOG_TELEMETRY, "TELEMETRY"},
        {LOG_RAKNET,    "RAKNET"},
        {LOG_SOUND,     "SOUND"},
        {LOG_SCRIPTING, "SCRIPTING"},
        {LOG_ITEMS,     "ITEMS"},
        {LOG_EDITOR,    "EDITOR"}
    };

    // 设置默认颜色
    categoryColors_ = {
        {LOG_INFO,      ConsoleColor::BRIGHT_WHITE},
        {LOG_WARN,      ConsoleColor::BRIGHT_YELLOW},
        {LOG_ERROR,     ConsoleColor::BRIGHT_RED},
        {LOG_PLATFORM,  ConsoleColor::RESET},
        {LOG_SYSTEM,    ConsoleColor::RESET},
        {LOG_NETWORK,   ConsoleColor::RESET}
        // 其他类别使用默认颜色
    };

    // 与 Logger.h 的 LOG_DEFAULT_ENABLED_CATEGORIES 保持一致：
    // LOG_VERBOSE 默认关闭（见头文件中的说明）
    enabledCategories_.store(LOG_DEFAULT_ENABLED_CATEGORIES, std::memory_order_relaxed);
}

void Logger::initialize(uint32_t enabledCategories) {
    // VERBOSE 类别由 verboseEnabled_ 这一**独立维度**决定 —— 任何调用方（含默认
    // 教训的同一套修法：凡「跨 initialize() 必须存活」的开关都做成独立维度。
    uint32_t mask = enabledCategories & ~((uint32_t)LOG_VERBOSE);
    if (verboseEnabled_.load(std::memory_order_relaxed)) {
        mask |= (uint32_t)LOG_VERBOSE;
    }
    enabledCategories_.store(mask, std::memory_order_relaxed);
}

void Logger::setCategoryColor(uint32_t category, const std::string& color) {
    std::lock_guard<std::mutex> lock(mutex_);
    categoryColors_[category] = color;
}

void Logger::enableCategory(uint32_t category) {
    std::lock_guard<std::mutex> lock(mutex_);
    enabledCategories_.fetch_or(category, std::memory_order_relaxed);
}

void Logger::disableCategory(uint32_t category) {
    std::lock_guard<std::mutex> lock(mutex_);
    enabledCategories_.fetch_and(~category, std::memory_order_relaxed);
}
void Logger::logv(uint32_t category, const char* format, ...) {
    if (!Params::logger) return;
    // 早期类别检查：若该类别被禁用，跳过 vsnprintf 与 std::string 构造
    if (!(category & enabledCategories_.load(std::memory_order_relaxed))) return;
    // 等级闸门（同 Logger::log）：--logger=error 时被裁掉的类别同样不走 vsnprintf。
    if (!levelAllows(category)) return;

    va_list args;
    va_start(args, format);

    // 计算需要的缓冲区大小
    va_list args_copy;
    va_copy(args_copy, args);
    int size = vsnprintf(nullptr, 0, format, args_copy);
    va_end(args_copy);

    if (size > 0) {
        // thread_local 复用格式化缓冲：logv 常见于逐包/逐事件诊断路径，
        // 每次 new vector 会把「打日志」变成一次堆分配。
        static thread_local std::vector<char> buffer;
        buffer.resize((size_t)size + 1);
        vsnprintf(buffer.data(), buffer.size(), format, args);

        // 调用模板 log 函数。直接传 const char*：模板内是 `oss << args`，
        // 传指针只会多做一次 strlen，省掉「先构造一份 std::string（一次堆分配）再流式输出」。
        // buffer 是 thread_local 且在本次调用期间有效，指针生命周期安全。
        log(category, buffer.data());
    }

    va_end(args);
}

std::string Logger::getCategoryName(uint32_t category) const {
    auto it = categoryNames_.find(category);
    if (it != categoryNames_.end()) {
        return it->second;
    }
    return "UNKNOWN";
}
