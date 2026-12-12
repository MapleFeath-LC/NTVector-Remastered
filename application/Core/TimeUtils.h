#pragma once
// 单调时钟（steady_clock，不受改时间 / NTP 校正影响）的唯一实现。
// 此前全库有 5 份各自复制的读数 + 3 种自造写法（steady_seconds_now / SteadyMs /
// 内联 cast），时基一改就会一半对一个半对。
// 约定：超时 / 间隔 / 时戳判据一律 NowMs()（整数毫秒）；只有「生命周期时长」这类
// 需要小数的地方用 NowSec()；各 TU 用 `using timeutil::NowMs;` 局部引入。

#include <chrono>
#include <cstdint>

namespace timeutil {

inline int64_t NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

// 秒（double）：给「存活时长/速率」这类需要小数的地方用。
// 刻意与 NowMs() 同源，保证两者不会因时基不同而对不上。
inline double NowSec() {
    return std::chrono::duration<double>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

} // namespace timeutil
