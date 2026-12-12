// ===========================================================================
//  impl_switch_check.cpp —— `Core/ImplSwitch.h` 纯逻辑层的行为对照
// ---------------------------------------------------------------------------
//  被测真身 = application/Core/ImplSwitch.h（同源 include，非拷贝）。
//  编译期用 `-I <mut_dir>` 排在 `-I application` 之前即可换成变异副本。
//
//  ⚠ 期望值来源说明（如实标注，不假装）：
//    这是一个**新增开关**，没有 Python 真身可以机械抽取期望值，因此下表是
//    **契约表**（人工定义的行为规格），不是 AST 派生值。为了让它仍然具备
//    「测试有检测力」的性质，配套脚本会自动生成**两份**变异副本
//    （Resolve 去掉 useCpp 联动 / PythonLauncherNeeded 丢掉 extraCallbacks 项）
//    并断言必须转红 —— 阳性对照成立，表才有意义。
//
//  退出码：0 = 全部符合契约；1 = 有不符
// ===========================================================================

#include "Core/ImplSwitch.h"

#include <cstdio>

namespace {

int g_total = 0;
int g_fail = 0;

void expect(const char* name, const char* value, bool got, bool want) {
    ++g_total;
    const bool ok = (got == want);
    if (!ok) ++g_fail;
    std::printf("  %s %-38s impl=%-8s got=%d want=%d\n",
                ok ? "[ OK ]" : "[FAIL]", name, value, (int)got, (int)want);
}

// ---------------------------------------------------------------------------
//  契约表：--impl 取值 × --no-extra-callbacks
//         -> (通道, extra_callbacks, 是否仍需 Python 启动器 init)
// ---------------------------------------------------------------------------
struct Case {
    const char* value;        // --impl 的取值（含非法值）
    bool        valid;        // 取值是否合法
    bool        effUseCpp;    // **生效**通道：合法时 = ParseUseCpp 的输出；
                              // 非法时 = 调用方保留的默认值（cpp=true），必须与
                              // 驱动里 useCpp 的哨兵初值一致
    bool        noExtra;      // 是否给了 --no-extra-callbacks
    bool        wantCpp;      // 收口后的通道
    bool        wantExtra;    // 收口后的 extra_callbacks
    bool        wantLauncher; // 是否仍需加载 init（Python 真身启动器）
};

const Case kCases[] = {
    //   value       valid  parsed  noExtra  wantCpp  wantExtra  wantLauncher
    { "cpp",          true,  true,   false,   true,    true,     false },  // 默认：C++ 全自理
    { "CPP",          true,  true,   false,   true,    true,     false },
    { "C++",          true,  true,   false,   true,    true,     false },
    { "cpp",          true,  true,   true,    true,    false,    true  },  // 只退额外回调 ⇒ start_game 回 Python
    { "python",       true,  false,  false,   false,   false,    true  },  // 连额外回调一起退
    { "Python",       true,  false,  false,   false,   false,    true  },
    { "py",           true,  false,  false,   false,   false,    true  },
    { "python",       true,  false,  true,    false,   false,    true  },
    { "",             false, true,   false,   true,    true,     false },  // 非法 -> 保留默认 cpp
    { "pytho",        false, true,   false,   true,    true,     false },
    { "CPP ",         false, true,   false,   true,    true,     false },  // 尾随空格 = 非法
    { "",             false, true,   true,    true,    false,    true  },
    { "--impl",       false, true,   false,   true,    true,     false },  // 把参数名当值 = 非法
};

// PythonLauncherNeeded 的真值表（行 = useCpp，列 = extra_callbacks）。
const bool kLauncherTable[2][2] = {
    /* useCpp=false */ { true,  true  },
    /* useCpp=true  */ { true,  false },
};

} // namespace

int main() {
    std::printf("== ImplSwitch 纯逻辑对照（契约表 %d 行）==\n",
                (int)(sizeof(kCases) / sizeof(kCases[0])));

    for (const Case& c : kCases) {
        // ① 取值解析：非法时**不得**写出 useCpp —— 先用哨兵占位再验它没被动过。
        bool useCpp = true;                       // 调用方的默认值（cpp）
        const bool valid = ImplSwitchLogic::ParseUseCpp(c.value, useCpp);
        expect("ParseUseCpp.valid", c.value, valid, c.valid);
        if (valid) {
            expect("ParseUseCpp.useCpp", c.value, useCpp, c.effUseCpp);
        }

        // ② 收口派生。哨兵故意取反，验证 Resolve 真的写出了两个值（而不是没碰）。
        bool outCpp = !c.effUseCpp;
        bool outExtra = !c.wantExtra;
        ImplSwitchLogic::Resolve(c.effUseCpp, c.noExtra, outCpp, outExtra);
        expect("Resolve.useCpp", c.value, outCpp, c.wantCpp);
        expect("Resolve.extra_callbacks", c.value, outExtra, c.wantExtra);

        // ③ 启动器判据：以**收口后的真实值**为输入，验证 init 是否仍需加载。
        //    这一条把「解析 -> 派生 -> 是否加载 init」串成整条链，防止某一环单独改动。
        expect("PythonLauncherNeeded", c.value,
               ImplSwitchLogic::PythonLauncherNeeded(outCpp, outExtra), c.wantLauncher);
    }

    std::printf("\n== PythonLauncherNeeded 真值表 ==\n");
    for (int useCpp = 0; useCpp < 2; ++useCpp) {
        for (int extra = 0; extra < 2; ++extra) {
            char label[24];
            std::snprintf(label, sizeof(label), "%s/%s",
                          useCpp ? "cpp" : "python", extra ? "extra" : "no-extra");
            expect("PythonLauncherNeeded", label,
                   ImplSwitchLogic::PythonLauncherNeeded(useCpp != 0, extra != 0),
                   kLauncherTable[useCpp][extra]);
        }
    }

    std::printf("断言：%d/%d 通过\n", g_total - g_fail, g_total);
    return g_fail == 0 ? 0 : 1;
}
