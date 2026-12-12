// tools/_stream_frames_stubs.cpp
// 仅供 tools/stream_frames_test 链接用的最小桩：只提供 LOG 宏需要的外部符号，
// 避免把整个生产 Logger 拉进测试目标。与 tools/stream_frames_test.sh 内联生成的
// _stubs.cpp **同源**（改一处必须同步另一处）。
#include "Core/StartupParams.h"
#include "Core/Logger.h"
#include <cstddef>

bool Params::logger = false;

Logger& Logger::getInstance() {
    // 对齐足够的原始存储，不做构造：本测试从不开启日志类别（Params::logger = false
    // 让 LOG 宏第一层就短路），返回的对象只要**地址稳定**即可 —— 与工程「单例刻意
    // 不析构」的既有约定同路数。
    static alignas(Logger) unsigned char storage[sizeof(Logger)];
    return *reinterpret_cast<Logger*>(storage);
}
