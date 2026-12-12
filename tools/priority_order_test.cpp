// 事件优先级降序派发 —— 对照实验（M16 方案 A）
//
// 目的：验证「注册表按 priority 分组、快照按 priority **降序**拼接」这一契约
//       （ToolDelta internal/packet_handler.py:14-88 的 sorted(keys, reverse=True)）
//       在**独立参考实现**下结果一致。
//
// ⚠ 防「自产自销」：本文件里的被测实现（Vec UnderTest）与参考实现（RefModel）
//   用**不同的数据结构**表达同一契约 ——
//     * 被测：unordered_map<uint32_t, map<int, vector<int>>>，反向遍历内层 map 拼接；
//     * 参考：vector<(priority, seq, id)>，按 (priority 降序, seq 升序) 稳定排序。
//   两者若在**随机语料**上逐元素相同，才说明「降序 + 组内保序」被真正实现。
//
// 覆盖：
//   C0 基本契约：多个 priority 混排 ⇒ 降序，且同组内保持注册先后
//   C1 同 priority 多 handler：组内顺序 = 注册顺序（禁排序打乱）
//   C2 单 priority：退化为注册顺序（与改造前逐元素一致 ⇒ 零回归基线）
//   C3 空注册表：快照返回空（不崩、不返回脏数据）
//   C4 负优先级：合法输入（int），须排在最末
//   C5 重复注册同一 handler：条目数 = 注册次数（不做去重 —— Vector 现状不去重）
//   C6 随机语料 200 轮：与参考模型逐元素比对
//   C7 反例：把降序改成升序 ⇒ 必须与参考模型**不一致**（证明 C0-C6 不是恒真）
//
// 退出码：0 = 全 PASS；1 = 有 FAIL

#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <map>
#include <unordered_map>
#include <vector>
#include <string>
#include <algorithm>

static int g_pass = 0;
static int g_fail = 0;

static void check(const char* name, bool ok, const std::string& detail = "") {
    if (ok) {
        ++g_pass;
        printf("  PASS  %-58s\n", name);
    }
    else {
        ++g_fail;
        printf("  FAIL  %-58s %s\n", name, detail.c_str());
    }
}

// ---------------------------------------------------------------------------
// 被测实现：与 PythonWrapperCallback.h 的注册表/快照**同构**
// ---------------------------------------------------------------------------
class VecUnderTest {
public:
    // 对应 PythonWrapperCallback::registerEventHandler(sid, handler, priority)
    void reg(uint32_t sid, int id, int priority, bool descending = true) {
        groups[sid][priority].push_back(id);
        if (descending) forced_desc = true;
    }

    // 对应 PythonWrapperCallback::trySnapshotHandlers
    // descending=false 用来做反例（C7）：证明升序实现会与参考模型不符。
    bool snapshot(uint32_t sid, std::vector<int>& dst, bool descending = true) const {
        dst.clear();
        auto it = groups.find(sid);
        if (it == groups.end() || it->second.empty()) return false;
        size_t total = 0;
        for (const auto& kv : it->second) total += kv.second.size();
        dst.reserve(total);
        if (descending) {
            // 契约：std::map 升序 ⇒ 反向遍历得降序
            for (auto git = it->second.rbegin(); git != it->second.rend(); ++git) {
                dst.insert(dst.end(), git->second.begin(), git->second.end());
            }
        }
        else {
            // 反例：正向遍历（顺序反了）
            for (auto git = it->second.begin(); git != it->second.end(); ++git) {
                dst.insert(dst.end(), git->second.begin(), git->second.end());
            }
        }
        return !dst.empty();
    }

private:
    std::unordered_map<uint32_t, std::map<int, std::vector<int>>> groups;
    bool forced_desc = true;
};

// ---------------------------------------------------------------------------
// 独立参考实现：flat 列表 + 稳定排序，数据结构与被测实现完全不同
// ---------------------------------------------------------------------------
class RefModel {
public:
    void reg(uint32_t sid, int id, int priority) {
        entries.push_back(Entry{sid, priority, seq++, id});
    }

    std::vector<int> snapshot(uint32_t sid) const {
        std::vector<Entry> sub;
        for (const auto& e : entries) {
            if (e.sid == sid) sub.push_back(e);
        }
        // priority 降序；同 priority 按注册序（seq）升序 —— 稳定语义
        std::stable_sort(sub.begin(), sub.end(), [](const Entry& a, const Entry& b) {
            if (a.priority != b.priority) return a.priority > b.priority;
            return a.seq < b.seq;
        });
        std::vector<int> out;
        for (const auto& e : sub) out.push_back(e.id);
        return out;
    }

private:
    struct Entry { uint32_t sid; int priority; int seq; int id; };
    std::vector<Entry> entries;
    int seq = 0;
};

// ---------------------------------------------------------------------------
static std::string join(const std::vector<int>& v) {
    std::string s;
    for (size_t i = 0; i < v.size(); ++i) {
        if (i) s += ",";
        s += std::to_string(v[i]);
    }
    return "[" + s + "]";
}

int main() {
    printf("=== 事件优先级降序派发 对照实验（M16 方案 A）===\n");

    // ---- C0 基本契约：降序 + 组内保序 ----
    {
        VecUnderTest u; RefModel r;
        u.reg(100, 1, 0);   r.reg(100, 1, 0);
        u.reg(100, 2, 100); r.reg(100, 2, 100);
        u.reg(100, 3, 0);   r.reg(100, 3, 0);
        u.reg(100, 4, -5);  r.reg(100, 4, -5);
        std::vector<int> got; bool has = u.snapshot(100, got);
        std::vector<int> want = r.snapshot(100);
        // 期望：priority 100 的 id2 最先；然后 priority 0 的 id1,id3（注册序）；最后 -5 的 id4
        std::vector<int> expect = {2, 1, 3, 4};
        check("C0 降序 + 组内保序", has && got == expect && got == want,
              "got=" + join(got) + " want=" + join(want));
    }

    // ---- C1 同 priority 多 handler ----
    {
        VecUnderTest u; RefModel r;
        for (int i = 10; i < 15; ++i) { u.reg(7, i, 5); r.reg(7, i, 5); }
        std::vector<int> got; u.snapshot(7, got);
        std::vector<int> want = r.snapshot(7);
        std::vector<int> expect = {10, 11, 12, 13, 14};
        check("C1 同 priority 组内 = 注册顺序", got == expect && got == want,
              "got=" + join(got));
    }

    // ---- C2 单 priority：零回归基线（与改造前逐元素一致） ----
    {
        VecUnderTest u; RefModel r;
        u.reg(50, 100, 0); u.reg(50, 200, 0); u.reg(50, 300, 0);
        r.reg(50, 100, 0); r.reg(50, 200, 0); r.reg(50, 300, 0);
        std::vector<int> got; u.snapshot(50, got);
        std::vector<int> expect = {100, 200, 300};
        check("C2 单 priority 退化为注册顺序", got == expect && got == r.snapshot(50),
              "got=" + join(got));
    }

    // ---- C3 空注册表 ----
    {
        VecUnderTest u;
        std::vector<int> got{999};
        bool has = u.snapshot(12345, got);
        check("C3 空注册表：返回 false 且清空 dst",
              has == false && got.empty(), "has=" + std::to_string(has) + " n=" + std::to_string(got.size()));
    }

    // ---- C4 负优先级排最末 ----
    {
        VecUnderTest u; RefModel r;
        u.reg(9, 1, 0);    r.reg(9, 1, 0);
        u.reg(9, 2, -100); r.reg(9, 2, -100);
        u.reg(9, 3, 100);  r.reg(9, 3, 100);
        std::vector<int> got; u.snapshot(9, got);
        std::vector<int> expect = {3, 1, 2};
        check("C4 负优先级排在最末", got == expect && got == r.snapshot(9),
              "got=" + join(got));
    }

    // ---- C5 重复注册不去重 ----
    {
        VecUnderTest u; RefModel r;
        u.reg(3, 42, 0); u.reg(3, 42, 0); r.reg(3, 42, 0); r.reg(3, 42, 0);
        std::vector<int> got; u.snapshot(3, got);
        check("C5 重复注册条目数 = 注册次数（不去重）",
              got.size() == 2 && got == r.snapshot(3), "n=" + std::to_string(got.size()));
    }

    // ---- C6 随机语料 200 轮：与参考模型逐元素比对 ----
    {
        int mismatches = 0;
        std::srand(20260929);
        for (int round = 0; round < 200; ++round) {
            VecUnderTest u; RefModel r;
            int n = 1 + std::rand() % 40;
            for (int i = 0; i < n; ++i) {
                uint32_t sid = (uint32_t)(std::rand() % 4);
                int pri = (std::rand() % 7) - 3;   // -3..3
                u.reg(sid, i, pri);
                r.reg(sid, i, pri);
            }
            for (uint32_t sid = 0; sid < 4; ++sid) {
                std::vector<int> got; u.snapshot(sid, got);
                if (got != r.snapshot(sid)) ++mismatches;
            }
        }
        check("C6 随机语料 200 轮 × 4 包ID 与参考模型一致",
              mismatches == 0, "mismatches=" + std::to_string(mismatches));
    }

    // ---- C7 反例：升序实现必须与参考模型不一致（防恒真） ----
    {
        VecUnderTest u; RefModel r;
        u.reg(1, 1, 10); r.reg(1, 1, 10);
        u.reg(1, 2, 20); r.reg(1, 2, 20);
        std::vector<int> asc; u.snapshot(1, asc, /*descending=*/false);
        std::vector<int> want = r.snapshot(1);      // {2,1}
        std::vector<int> expect_asc = {1, 2};
        check("C7 反例：升序实现 != 参考模型（证明前面不是恒真）",
              asc == expect_asc && asc != want,
              "asc=" + join(asc) + " want=" + join(want));
    }

    // ---- C8 多包ID 互不串扰 ----
    {
        VecUnderTest u; RefModel r;
        u.reg(11, 1, 0); r.reg(11, 1, 0);
        u.reg(22, 2, 0); r.reg(22, 2, 0);
        u.reg(11, 3, 5); r.reg(11, 3, 5);
        std::vector<int> g11, g22;
        u.snapshot(11, g11); u.snapshot(22, g22);
        check("C8 不同包 ID 的注册表互不串扰",
              g11 == std::vector<int>({3, 1}) && g22 == std::vector<int>({2})
              && g11 == r.snapshot(11) && g22 == r.snapshot(22),
              "g11=" + join(g11) + " g22=" + join(g22));
    }

    printf("\nTOTAL=%d PASS=%d FAIL=%d\n", g_pass + g_fail, g_pass, g_fail);
    return g_fail ? 1 : 0;
}
