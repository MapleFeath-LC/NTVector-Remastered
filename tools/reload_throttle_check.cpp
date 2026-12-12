// ============================================================================
//  reload_throttle_check.cpp —— 热重载节流（PluginLogic::PlanReloads /
//  MarkReloadDone）的契约表驱动
// ----------------------------------------------------------------------------
//  被测：application/Core/PluginManager.h（驱动同源 include，非拷贝）
//
//  ⚠ 期望值来源：本层是**新增**逻辑（单插件 10 秒窗口），无 Python 真身可 AST
//    派生 ⇒ 下表是人工规格（已在此如实标注），其检测力由
//    tools/reload_throttle_equiv_test.sh 的三条阳性对照证明。
//
//  退出码：0 = 契约表全过；1 = 有 FAIL
// ============================================================================
#include "Core/PluginManager.h"

#include <cstdio>
#include <map>
#include <set>
#include <string>
#include <vector>

using namespace PluginLogic;

static int g_total = 0;
static int g_fail  = 0;

static void expect(bool ok, const std::string& label) {
    ++g_total;
    if (ok) {
        std::printf("[ OK ] %s\n", label.c_str());
    } else {
        ++g_fail;
        std::printf("[FAIL] %s\n", label.c_str());
    }
}

static std::string Join(const std::vector<std::string>& v) {
    std::string s = "[";
    for (size_t i = 0; i < v.size(); ++i) { if (i) s += ","; s += v[i]; }
    return s + "]";
}

static std::vector<std::string> Names(const std::vector<DueReload>& v) {
    std::vector<std::string> out;
    for (size_t i = 0; i < v.size(); ++i) out.push_back(v[i].name);
    return out;
}

// 构造一次「插件 name 改了 files 里的文件」
static std::vector<ChangedPlugin> Ch(const std::string& name,
                                     const std::vector<std::string>& files) {
    ChangedPlugin c;
    c.name = name;
    c.files = files;
    return std::vector<ChangedPlugin>(1, c);
}

static std::set<std::string> Loaded(const std::string& a,
                                    const std::string& b = std::string(),
                                    const std::string& c = std::string()) {
    std::set<std::string> s;
    s.insert(a);
    if (!b.empty()) s.insert(b);
    if (!c.empty()) s.insert(c);
    return s;
}

int main() {
    const std::string A = "Alpha", B = "Beta";
    const long long W = kReloadMinIntervalMs;   // 10000

    // ---- 1) 首次变更立即执行，不等窗口 --------------------------------
    {
        std::map<std::string, ReloadThrottleState> t;
        const ReloadPlan p = PlanReloads(t, Ch(A, std::vector<std::string>(1, "Alpha/__init__.py")),
                                         Loaded(A), 1000);
        expect(Names(p.due) == std::vector<std::string>(1, A),
               "1) 首次变更立即执行（不因 lastMs=0 被窗口挡住）");
        expect(p.newlyDeferred.empty(), "1b) 首次变更不进 deferred");
        expect(p.due.size() == 1 && Join(p.due[0].files) == "[Alpha/__init__.py]",
               "1c) due.files 携带改动文件");
    }

    // ---- 2) 窗口内再变 ⇒ 推迟，不执行 ---------------------------------
    {
        std::map<std::string, ReloadThrottleState> t;
        PlanReloads(t, Ch(A, std::vector<std::string>(1, "Alpha/__init__.py")), Loaded(A), 1000);
        MarkReloadDone(t, A, 1000);
        const ReloadPlan p = PlanReloads(t, Ch(A, std::vector<std::string>(1, "Alpha/b.py")),
                                         Loaded(A), 1000 + W - 1);
        expect(p.due.empty(), "2) 窗口内（W-1ms）不执行");
        expect(p.newlyDeferred == std::vector<std::string>(1, A),
               "2b) 窗口内变更记入 deferred");
    }

    // ---- 3) 「已推迟」只记一次（否则 1.5s 轮询刷屏）--------------------
    {
        std::map<std::string, ReloadThrottleState> t;
        PlanReloads(t, Ch(A, std::vector<std::string>(1, "Alpha/__init__.py")), Loaded(A), 1000);
        MarkReloadDone(t, A, 1000);
        PlanReloads(t, Ch(A, std::vector<std::string>(1, "Alpha/b.py")), Loaded(A), 2000);
        const ReloadPlan p2 = PlanReloads(t, Ch(A, std::vector<std::string>(1, "Alpha/c.py")),
                                          Loaded(A), 3500);
        expect(p2.due.empty() && p2.newlyDeferred.empty(),
               "3) 同一窗口内第二次推迟不再重复记日志");
    }

    // ---- 4) 窗口到期补一次，且窗口内全部改动合并且保序去重 -------------
    {
        std::map<std::string, ReloadThrottleState> t;
        PlanReloads(t, Ch(A, std::vector<std::string>(1, "Alpha/__init__.py")), Loaded(A), 1000);
        MarkReloadDone(t, A, 1000);
        PlanReloads(t, Ch(A, std::vector<std::string>(1, "Alpha/b.py")), Loaded(A), 2000);
        PlanReloads(t, Ch(A, std::vector<std::string>(1, "Alpha/c.py")), Loaded(A), 3000);
        // 重复报同一个文件（例如两次保存都改了 c.py）不得重复记
        PlanReloads(t, Ch(A, std::vector<std::string>(1, "Alpha/c.py")), Loaded(A), 4000);
        const ReloadPlan p = PlanReloads(t, std::vector<ChangedPlugin>(), Loaded(A), 1000 + W);
        expect(Names(p.due) == std::vector<std::string>(1, A),
               "4) 窗口到期（=W）补一次重载");
        expect(p.due.size() == 1 && Join(p.due[0].files) == "[Alpha/b.py,Alpha/c.py]",
               "4b) 窗口内改动合并、保序去重（got " +
                   (p.due.empty() ? std::string("<none>") : Join(p.due[0].files)) + "）");
    }

    // ---- 5) 按插件名分别计时：A 刚重载，B 的改动立即执行 ---------------
    {
        std::map<std::string, ReloadThrottleState> t;
        PlanReloads(t, Ch(A, std::vector<std::string>(1, "Alpha/__init__.py")), Loaded(A, B), 1000);
        MarkReloadDone(t, A, 1000);
        const ReloadPlan p = PlanReloads(t, Ch(B, std::vector<std::string>(1, "Beta/__init__.py")),
                                         Loaded(A, B), 1200);
        expect(Names(p.due) == std::vector<std::string>(1, B),
               "5) 不同插件互不影响（B 不被 A 的窗口吞掉）");
        expect(p.newlyDeferred.empty(), "5b) B 不进 deferred");
    }

    // ---- 6) 同一插件本轮改 N 个文件 ⇒ 只排一次重载 ---------------------
    {
        std::map<std::string, ReloadThrottleState> t;
        std::vector<std::string> f;
        f.push_back("Alpha/a.py"); f.push_back("Alpha/b.py"); f.push_back("Alpha/c.py");
        const ReloadPlan p = PlanReloads(t, Ch(A, f), Loaded(A), 1000);
        expect(p.due.size() == 1, "6) 多文件只排一次重载");
        expect(p.due.size() == 1 && Join(p.due[0].files) == "[Alpha/a.py,Alpha/b.py,Alpha/c.py]",
               "6b) files 保序");
    }

    // ---- 7) 已卸载插件的待重载作废 -------------------------------------
    {
        std::map<std::string, ReloadThrottleState> t;
        PlanReloads(t, Ch(A, std::vector<std::string>(1, "Alpha/__init__.py")), Loaded(A), 1000);
        MarkReloadDone(t, A, 1000);
        PlanReloads(t, Ch(A, std::vector<std::string>(1, "Alpha/b.py")), Loaded(A), 2000);
        // 插件被卸载：loaded 里不再有 A ⇒ 到期也不得重载
        const ReloadPlan p = PlanReloads(t, std::vector<ChangedPlugin>(), Loaded(B), 1000 + W);
        expect(p.due.empty(), "7) 已卸载插件不重载");
        expect(t.find(A) == t.end(), "7b) 已卸载插件的节流条目被清掉（不泄漏）");
    }

    // ---- 8) MarkReloadDone 推进窗口起点，完成后 pending 清空 -----------
    {
        std::map<std::string, ReloadThrottleState> t;
        PlanReloads(t, Ch(A, std::vector<std::string>(1, "Alpha/__init__.py")), Loaded(A), 1000);
        MarkReloadDone(t, A, 5000);
        expect(t[A].hasReloaded && t[A].lastMs == 5000, "8) MarkReloadDone 写入完成时刻");
        expect(!t[A].pending && t[A].pendingFiles.empty(), "8b) MarkReloadDone 清空 pending");
        // 完成时刻起算窗口（不是计划时刻）：从 5000 起 W-1 内仍推迟
        const ReloadPlan p = PlanReloads(t, Ch(A, std::vector<std::string>(1, "Alpha/b.py")),
                                         Loaded(A), 5000 + W - 1);
        expect(p.due.empty(), "8c) 窗口从「完成时刻」起算（间隔不缩水）");
    }

    // ---- 9) 重载失败也推进窗口（不刷屏；窗口内新改动到期再补）----------
    {
        std::map<std::string, ReloadThrottleState> t;
        PlanReloads(t, Ch(A, std::vector<std::string>(1, "Alpha/__init__.py")), Loaded(A), 1000);
        MarkReloadDone(t, A, 1000);   // 调用方在 ok==false 时同样调用
        // 窗口内反复变更：每轮都推迟，不重撞
        bool allDeferred = true;
        for (long long ms = 2000; ms < 1000 + W; ms += 1500) {
            const ReloadPlan p = PlanReloads(t, Ch(A, std::vector<std::string>(1, "Alpha/b.py")),
                                             Loaded(A), ms);
            if (!p.due.empty()) allDeferred = false;
        }
        expect(allDeferred, "9) 失败后窗口内每轮都被挡（不刷屏）");
        const ReloadPlan p = PlanReloads(t, std::vector<ChangedPlugin>(), Loaded(A), 1000 + W);
        expect(Names(p.due) == std::vector<std::string>(1, A),
               "9b) 窗口内累积的改动到期补一次（不丢改动）");
    }

    // ---- 10) 窗口边界：since == W 执行，since == W-1 推迟 ---------------
    {
        std::map<std::string, ReloadThrottleState> t;
        PlanReloads(t, Ch(A, std::vector<std::string>(1, "Alpha/__init__.py")), Loaded(A), 0);
        MarkReloadDone(t, A, 0);
        const ReloadPlan p1 = PlanReloads(t, Ch(A, std::vector<std::string>(1, "Alpha/b.py")),
                                          Loaded(A), W - 1);
        expect(p1.due.empty(), "10) since = W-1 ⇒ 推迟");
        const ReloadPlan p2 = PlanReloads(t, std::vector<ChangedPlugin>(), Loaded(A), W);
        expect(Names(p2.due) == std::vector<std::string>(1, A), "10b) since = W ⇒ 执行");
    }

    // ---- 11) MarkReloadDone 对未知名字是 no-op ------------------------
    {
        std::map<std::string, ReloadThrottleState> t;
        MarkReloadDone(t, "Ghost", 1234);
        expect(t.empty(), "11) MarkReloadDone 对未登记插件不插入新条目");
    }

    // ---- 12) 空闲插件（无 pending）不重复排队 -------------------------
    {
        std::map<std::string, ReloadThrottleState> t;
        PlanReloads(t, Ch(A, std::vector<std::string>(1, "Alpha/__init__.py")), Loaded(A), 1000);
        MarkReloadDone(t, A, 1000);
        const ReloadPlan p = PlanReloads(t, std::vector<ChangedPlugin>(), Loaded(A), 1000 + W * 5);
        expect(p.due.empty(), "12) 无新变更时到期也不空转重载");
    }

    std::printf("---- reload_throttle 契约表：%d 条，FAIL = %d ----\n", g_total, g_fail);
    return g_fail ? 1 : 0;
}
