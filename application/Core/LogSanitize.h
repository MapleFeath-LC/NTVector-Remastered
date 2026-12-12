#pragma once
#include <string>

namespace LogSanitize {

// 只读扫描：判断整行是否已经安全。绝大多数日志行（含 Logger 自己加的 SGR 颜色）
// 不含 OSC/非 SGR CSI/控制字符，此时直接返回，避免每条日志都分配一份新字符串。
// 判定口径与 SanitizeInPlace 完全一致：SGR 保留、\n/\t 保留，其余 ESC/C0/DEL 视为不安全。
inline bool IsSafe(const std::string& s) {
    for (size_t i = 0; i < s.size();) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c == 0x1b) {
            if (i + 1 >= s.size() || s[i + 1] != '[') return false;
            size_t j = i + 2;
            bool paramsOk = true;
            while (j < s.size()) {
                const unsigned char d = static_cast<unsigned char>(s[j]);
                if (d >= 0x40 && d <= 0x7e) break; // final byte
                if (!((d >= '0' && d <= '9') || d == ';')) paramsOk = false;
                ++j;
            }
            if (j >= s.size() || s[j] != 'm' || !paramsOk) return false;
            i = j + 1;
            continue;
        }
        if (c == '\n' || c == '\t') { ++i; continue; }
        if (c < 0x20 || c == 0x7f) return false;
        ++i;
    }
    return true;
}

// 日志行终端安全：不可信字符串可能带 OSC/CSI/控制字符。
// 保留 SGR（ESC [ 数字或; 结尾 m）以维持 Logger 颜色；其余 ESC/CSI/OSC 全部丢弃。
// C0 控制字符除 '\n'/'\t' 外丢弃；DEL(0x7f) 丢弃。纯头文件、无第三方依赖。
inline void SanitizeInPlace(std::string& s) {
    // 快路径：已经安全的行不分配、不拷贝，只付一次只读扫描。
    if (IsSafe(s)) return;

    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c == 0x1b) { // ESC
            // CSI: ESC [ ... final byte 0x40-0x7e
            if (i + 1 < s.size() && s[i + 1] == '[') {
                size_t j = i + 2;
                bool paramsOk = true;
                while (j < s.size()) {
                    const unsigned char d = static_cast<unsigned char>(s[j]);
                    if (d >= 0x40 && d <= 0x7e) break; // final byte
                    if (!((d >= '0' && d <= '9') || d == ';')) paramsOk = false;
                    ++j;
                }
                if (j < s.size() && s[j] == 'm' && paramsOk) {
                    out.append(s, i, j - i + 1); // 保留 SGR
                    i = j + 1;
                    continue;
                }
                if (j < s.size()) { i = j + 1; continue; } // 丢弃非 SGR CSI（含清屏）
                i = s.size();
                continue;
            }
            // OSC: ESC ] ... BEL 或 ST（ESC 后跟反斜杠）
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
            // 其他 ESC：丢弃 ESC 与紧随的一个字节
            i += (i + 1 < s.size()) ? 2 : 1;
            continue;
        }
        if (c == '\n' || c == '\t') {
            out.push_back(s[i++]);
            continue;
        }
        if (c < 0x20 || c == 0x7f) { // 其他 C0 与 DEL
            ++i;
            continue;
        }
        out.push_back(s[i++]);
    }
    s.swap(out);
}

} // namespace LogSanitize
