// ===========================================================================
//  log_level_check.cpp —— `Core/LogLevelLogic.h` 纯逻辑层的行为对照
// ---------------------------------------------------------------------------
//  被测真身 = application/Core/LogLevelLogic.h（同源 include，非拷贝）。
//  编译期用 `-I <mut_dir>` 排在 `-I application` 之前即可换成变异副本。
//
//  ⚠ 期望值来源说明（如实标注，不假装）：
//    这是**新增开关**（--logger 的等级维度），没有 Python 真身可以机械抽取
//    期望值，因此下表是**契约表**（人工定义的行为规格），不是 AST 派生值。
//    为了让它仍然具备「测试有检测力」的性质，配套脚本会自动生成**两个**
//    变异副本（① ShouldEmit 去掉等级裁剪 ⇒ 恒放行；② ParseLevel 把 error
//    解析成 All）并断言两者都必须转红 —— 阳性对照成立，表才有意义。
//
//  退出码：0 = 全部符合契约；1 = 有不符
// ===========================================================================

#include "Core/LogLevelLogic.h"

#include <cstdio>
#include <string>

namespace {

int g_total = 0;
int g_fail = 0;

void expect(const char* name, const char* value, bool got, bool want) {
    ++g_total;
    const bool ok = (got == want);
    if (!ok) ++g_fail;
    std::printf("  %s %-34s arg=%-10s got=%d want=%d\n",
                ok ? "[ OK ]" : "[FAIL]", name, value, (int)got, (int)want);
}

void expectInt(const char* name, long got, long want) {
    ++g_total;
    const bool ok = (got == want);
    if (!ok) ++g_fail;
    std::printf("  %s %-34s got=%ld want=%ld\n",
                ok ? "[ OK ]" : "[FAIL]", name, got, want);
}

// ---------------------------------------------------------------------------
//  契约表 ①：--logger= 取值 -> (是否合法, 等级)
// ---------------------------------------------------------------------------
struct Case {
    const char*          value;
    bool                 valid;
    LogLevelLogic::Level level;   // valid=false 时该列无意义（out 必须不被写出）
};

const Case kCases[] = {
    { "all",       true,  LogLevelLogic::Level::All },
    { "ALL",       true,  LogLevelLogic::Level::All },
    { "All",       true,  LogLevelLogic::Level::All },
    { "error",     true,  LogLevelLogic::Level::ErrorOnly },
    { "ERROR",     true,  LogLevelLogic::Level::ErrorOnly },
    { "Error",     true,  LogLevelLogic::Level::ErrorOnly },
    { "err",       true,  LogLevelLogic::Level::ErrorOnly },
    { "ERR",       true,  LogLevelLogic::Level::ErrorOnly },
    { "errors",    true,  LogLevelLogic::Level::ErrorOnly },
    { "ERRORS",    true,  LogLevelLogic::Level::ErrorOnly },
    // ---- 以下非法 ----
    { "",          false, LogLevelLogic::Level::All },   // `--logger=` 空串
    { "warn",      false, LogLevelLogic::Level::All },   // 未支持的等级
    { "info",      false, LogLevelLogic::Level::All },   // 未支持的等级
    { "all ",      false, LogLevelLogic::Level::All },   // 尾随空格
    { " err",      false, LogLevelLogic::Level::All },   // 前导空格
    { "errno",     false, LogLevelLogic::Level::All },   // 前缀像但不是
    { "ErrorOnly", false, LogLevelLogic::Level::All },   // 内部枚举名不是合法取值
    { "cpp",       false, LogLevelLogic::Level::All },   // 与 --impl 取值混淆
};

// ---------------------------------------------------------------------------
//  契约表 ②：等级 × 类别位 -> 是否放行
// ---------------------------------------------------------------------------
struct EmitCase {
    LogLevelLogic::Level level;
    uint32_t             category;
    bool                 want;
    const char*          note;
};

const uint32_t bInfo = (1u << 0);
const uint32_t bWarn = (1u << 1);

const EmitCase kEmit[] = {
    { LogLevelLogic::Level::All,       LogLevelLogic::kErrorBit,     true,
      "All/error" },
    { LogLevelLogic::Level::All,       bInfo,                        true,
      "All/info" },
    { LogLevelLogic::Level::All,       bWarn,                        true,
      "All/warn" },
    { LogLevelLogic::Level::All,       0u,                           true,
      "All/category==0(不吞旧输出)" },
    { LogLevelLogic::Level::ErrorOnly, LogLevelLogic::kErrorBit,     true,
      "ErrorOnly/error" },
    { LogLevelLogic::Level::ErrorOnly, bWarn,                        false,
      "ErrorOnly/warn(裁掉)" },
    { LogLevelLogic::Level::ErrorOnly, bInfo,                        false,
      "ErrorOnly/info(裁掉)" },
    { LogLevelLogic::Level::ErrorOnly, 0u,                           false,
      "ErrorOnly/category==0(裁掉)" },
    { LogLevelLogic::Level::ErrorOnly, LogLevelLogic::kErrorBit | bInfo, true,
      "ErrorOnly/复合含error位(放行)" },
    { LogLevelLogic::Level::ErrorOnly, bWarn | bInfo,                false,
      "ErrorOnly/复合无error位(裁掉)" },
};

} // namespace

int main() {
    std::printf("== LogLevelLogic 纯逻辑对照（取值表 %d 行 / 放行表 %d 行）==\n",
                (int)(sizeof(kCases) / sizeof(kCases[0])),
                (int)(sizeof(kEmit) / sizeof(kEmit[0])));

    // ① kErrorBit 的字面值（跨文件「kErrorBit == LOG_ERROR」由
    //    tools/_audit_crash.py 判据 Q3 机械校验，不在本驱动里 static_assert，
    //    以免把 Logger.h 的依赖拖进这个零依赖对照实验）。
    expectInt("kErrorBit == (1u<<2)", (long)LogLevelLogic::kErrorBit, (long)(1u << 2));

    // ② 取值解析。非法时**不得写出** out —— 先用哨兵占位，再验它没被动过。
    for (const Case& c : kCases) {
        LogLevelLogic::Level out = LogLevelLogic::Level::ErrorOnly;  // 哨兵
        const bool valid = LogLevelLogic::ParseLevel(c.value, out);
        expect("ParseLevel.valid", c.value, valid, c.valid);
        if (valid) {
            expect("ParseLevel.level", c.value, out == c.level, true);
        } else {
            // 非法 ⇒ 哨兵必须原样保留（证明「不写出」契约成立）
            expect("ParseLevel.left-untouched", c.value,
                   out == LogLevelLogic::Level::ErrorOnly, true);
        }
    }

    // ③ 放行规则
    for (const EmitCase& e : kEmit) {
        expect(e.note, "", LogLevelLogic::ShouldEmit(e.level, e.category), e.want);
    }

    // ④ Describe 往返
    expect("Describe(All)",
           "all",
           std::string(LogLevelLogic::Describe(LogLevelLogic::Level::All)) == "all",
           true);
    expect("Describe(ErrorOnly)",
           "error",
           std::string(LogLevelLogic::Describe(LogLevelLogic::Level::ErrorOnly)) == "error",
           true);

    std::printf("断言：%d/%d 通过\n", g_total - g_fail, g_total);
    return g_fail == 0 ? 0 : 1;
}
