// 微基准：LogSanitize::SanitizeInPlace 在“干净日志”和“带 SGR 颜色日志”上的开销。
//
// 目的：R83 的终端转义加固在 Logger 每条日志上执行。若实现无条件分配/拷贝，
// 高频日志会多付一次整行内存分配；本基准分别测 plain / colored 两类输入。
//
// 构建：随 build_tools 的 log_sanitize_bench 目标；Release /O2。
// 运行：build_tools\Release\log_sanitize_bench.exe [iterations] [size_kb]
// 输出：ns/op 与 MB/s（只统计 SanitizeInPlace，不含字符串构造）。

#include "../application/Core/LogSanitize.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace {

// R83 优化前的基线实现（无条件分配 + 整行重建），仅用于同进程 A/B 对照。
// 与旧实现逐字节等价；不参与生产代码。
namespace baseline {

inline void SanitizeInPlace(std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c == 0x1b) {
            if (i + 1 < s.size() && s[i + 1] == '[') {
                size_t j = i + 2;
                bool paramsOk = true;
                while (j < s.size()) {
                    const unsigned char d = static_cast<unsigned char>(s[j]);
                    if (d >= 0x40 && d <= 0x7e) break;
                    if (!((d >= '0' && d <= '9') || d == ';')) paramsOk = false;
                    ++j;
                }
                if (j < s.size() && s[j] == 'm' && paramsOk) {
                    out.append(s, i, j - i + 1);
                    i = j + 1;
                    continue;
                }
                if (j < s.size()) { i = j + 1; continue; }
                i = s.size();
                continue;
            }
            if (i + 1 < s.size() && s[i + 1] == ']') {
                size_t j = i + 2;
                while (j < s.size()) {
                    if (s[j] == '\a') { ++j; break; }
                    if (s[j] == 0x1b && j + 1 < s.size() && s[j + 1] == '\\') { j += 2; break; }
                    ++j;
                }
                i = j;
                continue;
            }
            i += (i + 1 < s.size()) ? 2 : 1;
            continue;
        }
        if (c == '\n' || c == '\t') { out.push_back(s[i++]); continue; }
        if (c < 0x20 || c == 0x7f) { ++i; continue; }
        out.push_back(s[i++]);
    }
    s.swap(out);
}

} // namespace baseline

std::string MakePlain(size_t targetBytes) {
    const std::string line = "[INFO] player Steve joined the server, chunk=(12,34) latency=23ms\n";
    std::string s;
    s.reserve(targetBytes + line.size());
    while (s.size() < targetBytes) s += line;
    return s;
}

std::string MakeColored(size_t targetBytes) {
    const std::string line =
        "\x1b[32m[INFO]\x1b[0m player Steve joined the server, chunk=(12,34) latency=23ms\n";
    std::string s;
    s.reserve(targetBytes + line.size());
    while (s.size() < targetBytes) s += line;
    return s;
}

template <typename Fn>
void Bench(const char* name, const std::string& src, int iterations, Fn fn) {
    // 输入是安全行（Sanitize 不会改写内容），因此同一份缓冲可重复使用；
    // 计时只覆盖 SanitizeInPlace，不把每轮的整行拷贝算进去。
    // 以 100 次为一组取样，避免 steady_clock 的单次读取开销压过被测逻辑。
    std::string s = src;
    for (int i = 0; i < 10; ++i) fn(s);
    constexpr int kBlock = 100;
    const int blocks = iterations > kBlock ? iterations / kBlock : 1;
    std::vector<double> samples;
    samples.reserve(blocks);
    double totalNs = 0;
    for (int b = 0; b < blocks; ++b) {
        const auto begin = std::chrono::steady_clock::now();
        for (int i = 0; i < kBlock; ++i) fn(s);
        const auto end = std::chrono::steady_clock::now();
        const double ns = std::chrono::duration<double, std::nano>(end - begin).count();
        totalNs += ns;
        samples.push_back(ns / kBlock);
    }
    std::sort(samples.begin(), samples.end());
    const double perOp = totalNs / (double)(blocks * kBlock);
    const double mb = (double)src.size() * blocks * kBlock / (1024.0 * 1024.0);
    const double sec = totalNs / 1e9;
    const double p50 = samples[samples.size() / 2];
    const double p95 = samples[(size_t)(samples.size() * 0.95)];
    const double p99 = samples[(size_t)(samples.size() * 0.99)];
    std::printf("%-9s bytes=%-7zu avg=%-9.0f p50=%-9.0f p95=%-9.0f p99=%-9.0f MB/s=%.1f\n",
                name, src.size(), perOp, p50, p95, p99, mb / sec);
}

} // namespace

int main(int argc, char** argv) {
    int iterations = argc > 1 ? std::atoi(argv[1]) : 200;
    int sizeKb = argc > 2 ? std::atoi(argv[2]) : 256;
    if (iterations <= 0) iterations = 200;
    if (sizeKb <= 0) sizeKb = 256;

    const std::string plain = MakePlain((size_t)sizeKb * 1024);
    const std::string colored = MakeColored((size_t)sizeKb * 1024);

    std::printf("log_sanitize_bench iterations=%d size=%dKB\n", iterations, sizeKb);
    Bench("plain-old", plain, iterations,
          [](std::string& s) { baseline::SanitizeInPlace(s); });
    Bench("plain-new", plain, iterations,
          [](std::string& s) { LogSanitize::SanitizeInPlace(s); });
    Bench("color-old", colored, iterations,
          [](std::string& s) { baseline::SanitizeInPlace(s); });
    Bench("color-new", colored, iterations,
          [](std::string& s) { LogSanitize::SanitizeInPlace(s); });
    return 0;
}
