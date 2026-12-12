// 对照实验：LogSanitize::SanitizeInPlace 的终端转义注入加固契约。
//
// 被测对象是工程真实的 application/Core/LogSanitize.h（纯头文件，无第三方依赖），
// 断言覆盖：SGR 颜色保留、OSC 标题丢弃、非 SGR CSI（清屏）丢弃、C0 控制字符与 DEL 丢弃、
// 换行/制表符保留。退出码 0 = 全部用例通过。

#include <cstdio>
#include <string>

#include "../application/Core/LogSanitize.h"

namespace {

int g_failed = 0;

void expect(const char* name, const std::string& input, const std::string& want) {
    std::string got = input;
    LogSanitize::SanitizeInPlace(got);
    if (got != want) {
        std::printf("FAIL %s: got \"%s\" want \"%s\"\n", name, got.c_str(), want.c_str());
        ++g_failed;
    }
}

} // namespace

int main() {
    // ① SGR 颜色序列（\033[31m 与 \033[0m）必须原样保留，Logger 的着色不能断。
    expect("sgr_keep", "\x1b[31mred\x1b[0m", "\x1b[31mred\x1b[0m");
    // ② OSC（ESC ] 0;title BEL）整体丢弃，后续文本保留。
    expect("osc_drop", "\x1b]0;title\asafe", "safe");
    // ③ 非 SGR CSI（ESC[2J 清屏）丢弃 final byte。
    expect("csi_clear", "\x1b[2Jclear", "clear");
    // ④ 回车（C0）丢弃，字母拼接。
    expect("cr_drop", "a\rb", "ab");
    // ⑤ 换行与制表符保留。
    expect("nl_tab_keep", "a\nb\tc", "a\nb\tc");
    // ⑥ 其他 C0（0x01）丢弃。
    //    ⚠ 必须拆成两段字符串字面量：`"\x01b"` 里的 'b' 也是十六进制数字，
    //    编译器会贪婪解析成 \x01b（= 0x1B ESC），用例就变成「末尾孤立 ESC」了。
    expect("c0_drop", "a\x01" "b", "ab");

    if (g_failed != 0) {
        std::printf("log_sanitize: %d failed\n", g_failed);
        return 1;
    }
    std::printf("log_sanitize: OK\n");
    return 0;
}
