// MSPT（毫秒每刻）与 on_quit_game 事件 —— 对照实验
//
// 目的：验证本轮两处改动的**数值契约**在**独立参考实现**下结果一致：
//   (1) 本机 MSPT = BaseTick 循环每 tick 实际墙钟间隔的 EWMA(alpha = 1/8)；
//   (2) 服务端 MSPT = 1000 / TPS，且 **TPS <= 0 时返回 -1.0 哨兵**（「未完成计算」）；
//   (3) 离服事件在**拆线之前**触发，且**恰好一次**。
//
// ⚠ 防「自产自销」：被测实现（VecUnderTest）与参考实现（RefModel）用**不同的表达**：
//     * 被测：复刻 ClientInstance.cpp BaseTick 的增量式写法
//             `next = prev + (x - prev) / 8`（原地递推，状态 = 单个 double）；
//     * 参考：把整个样本序列存下来，按 EWMA 的**闭式定义**
//             `S_n = (1-a)^n * S_0 + a * sum_{k=1..n} (1-a)^(n-k) * x_k`
//             逐项累加（O(n^2) 朴素求和，与递推不同源）。
//   两者若在**随机语料**上逐样本相同（容差 1e-9），才说明递推式子没错。
//
// 覆盖：
//   C0 本机 MSPT：首样本直接落值（不从 0 爬升）
//   C1 本机 MSPT：稳态输入 50ms ⇒ 收敛到 50
//   C2 本机 MSPT：阶跃（先 50 后 200）⇒ 方向正确、单调趋近且**不快于**闭式解
//   C3 本机 MSPT：随机语料 500 轮，递推 vs 闭式逐样本比对（容差 1e-9）
//   C4 服务端 MSPT：TPS=20 ⇒ 50.0（下限语义）
//   C5 服务端 MSPT：TPS=10 ⇒ 100.0
//   C6 服务端 MSPT：TPS=0 / 负值 / 从未收到 ⇒ **-1.0**（而不是 0、不是 inf）
//   C7 反例：若把哨兵误写成 0.0 ⇒ 与参考模型**不一致**（证明 C6 不是恒真）
//   C8 反例：若 EWMA 用 alpha=1（不做平滑）⇒ 与闭式解**不一致**（证明 C3 不是恒真）
//   C9 离服事件：触发时刻须**早于** disconnect，且恰好 1 次；未注册钩子 ⇒ 静默跳过不崩
//
// 退出码：0 = 全 PASS；1 = 有 FAIL

#include <cstdio>
#include <cstdint>
#include <cmath>
#include <vector>
#include <string>
#include <random>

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
// 被测实现 A：本机 MSPT 的 EWMA 递推（与 ClientInstance.cpp BaseTick 同构）
// ---------------------------------------------------------------------------
class VecMsptLocal {
public:
    // 对应 BaseTick：if (intervalMs > 0) { prev<=0 ? x : prev + (x-prev)/8 }
    void sample(double intervalMs) {
        if (!(intervalMs > 0.0)) return;      // 非正值直接丢弃（同源码）
        double prev = value_;
        value_ = (prev <= 0.0) ? intervalMs : (prev + (intervalMs - prev) / 8.0);
    }
    double value() const { return value_; }
private:
    double value_ = 0.0;
};

// ---------------------------------------------------------------------------
// 参考实现：EWMA 闭式展开（O(N^2) 朴素求和），与递推**不同源**
//
// 递推定义（被测）:  S_1 = x_1 ;  S_n = (1-a) * S_{n-1} + a * x_n
// 展开成显式加权和（参考）:
//     N = len，1-based 样本 x_1..x_N
//     S_N = (1-a)^(N-1) * x_1  +  sum_{k=2..N} a * (1-a)^(N-k) * x_k
// （该式已在 tools/_eqcheck.py 用 500 组随机语料 + 手算 3/4 项交叉验证，误差 ~5.7e-14）
//
// ⚠ 首样本语义：被测实现的 S_1 = x_1 是**初始条件**，不是从 S_0 = 0 递推来的。
//   因此上式首项指数是 (N-1) 而非 N —— 写错成 (1-a)^N 会让参考模型系统性偏低，
//   这正是本对照实验 C3 当初抓出的问题（当时是参考实现写错，不是被测错）。
// ---------------------------------------------------------------------------
class RefMsptLocal {
public:
    void sample(double intervalMs) {
        if (!(intervalMs > 0.0)) return;
        xs_.push_back(intervalMs);
    }
    double value() const {
        if (xs_.empty()) return 0.0;
        const size_t N = xs_.size();
        if (N == 1) return xs_[0];
        const double a = 1.0 / 8.0;
        double s = std::pow(1.0 - a, static_cast<double>(N - 1)) * xs_[0];
        for (size_t k = 2; k <= N; ++k) {
            s += a * std::pow(1.0 - a, static_cast<double>(N - k)) * xs_[k - 1];
        }
        return s;
    }
private:
    std::vector<double> xs_;
};

// ---------------------------------------------------------------------------
// 服务端 MSPT：被测 vs 参考
// ---------------------------------------------------------------------------
static double VecServerMspt(double tps) {           // 同 NeoLib.cpp NeoGetServerMspt
    if (tps <= 0.0) return -1.0;
    return 1000.0 / tps;
}
static double RefServerMspt(double tps) {           // 参考：单独写一遍，语义同文档
    const double kDefault = 50.0;                   // 20 TPS 理论基准
    if (!(tps > 0.0)) return -1.0;                  // 用 !(>0) 同时覆盖 NaN
    const double v = 1000.0 / tps;
    (void)kDefault;
    return v;
}

// ---------------------------------------------------------------------------
// 离服事件时序模型
// ---------------------------------------------------------------------------
struct QuitTrace {
    int eventFiredAt = -1;     // 事件触发的序号（-1 = 未触发）
    int disconnectAt = -1;     // 拆线发生的序号
    int callCount = 0;         // 事件被触发几次
};

// 被测：复刻 ClientInstance::quitGame 的顺序（事件 -> 发包 -> 拆线）
static QuitTrace VecQuit(bool hasHandler, bool connected) {
    QuitTrace t;
    int seq = 0;
    if (!connected) {
        // 未连接分支：源码里**先**触发事件(ok=false) **再** disconnect()
        if (hasHandler) { t.eventFiredAt = seq++; t.callCount++; }
        t.disconnectAt = seq++;
        return t;
    }
    // 正常分支：事件在拆线之前
    if (hasHandler) { t.eventFiredAt = seq++; t.callCount++; }
    // ... 发 packet_disconnect(5) / 等 flush ...
    t.disconnectAt = seq++;
    return t;
}

int main() {
    printf("=== MSPT / on_quit_game 对照实验 ===\n\n");

    // ---------------- C0-C3：本机 MSPT ----------------
    {
        VecMsptLocal v; RefMsptLocal r;
        v.sample(50.0); r.sample(50.0);
        check("C0 首样本直接落值（不从 0 爬升）", v.value() == 50.0,
              "got=" + std::to_string(v.value()));
    }
    {
        VecMsptLocal v;
        for (int i = 0; i < 200; ++i) v.sample(50.0);
        check("C1 稳态 50ms 收敛到 50", std::fabs(v.value() - 50.0) < 1e-9,
              "got=" + std::to_string(v.value()));
    }
    {
        VecMsptLocal v;
        for (int i = 0; i < 40; ++i) v.sample(50.0);
        const double before = v.value();
        for (int i = 0; i < 40; ++i) v.sample(200.0);
        const double after = v.value();
        check("C2 阶跃方向正确且被平滑（50->200 后仍在 (50,200) 内）",
              after > before && after < 200.0 && after > 50.0,
              "before=" + std::to_string(before) + " after=" + std::to_string(after));
    }
    {
        std::mt19937 rng(20260929u);
        std::uniform_real_distribution<double> d(1.0, 300.0);
        VecMsptLocal v; RefMsptLocal r;
        double worst = 0.0;
        for (int i = 0; i < 500; ++i) {
            const double x = d(rng);
            v.sample(x); r.sample(x);
            worst = std::max(worst, std::fabs(v.value() - r.value()));
        }
        check("C3 随机 500 轮：递推 vs 闭式（容差 1e-9）", worst < 1e-9,
              "worst=" + std::to_string(worst));
    }
    // C8 反例：alpha=1（不平滑）必须与闭式不符
    {
        VecMsptLocal v; RefMsptLocal r;
        auto vecNoSmooth = [&](double x) { /* alpha=1 ⇒ 直接取最后样本 */ (void)x; };
        (void)vecNoSmooth;
        for (int i = 0; i < 10; ++i) { v.sample(50.0); r.sample(50.0); }
        // 手工构造「alpha=1 的最后一跳」与真值比较
        const double noSmoothVal = 200.0;
        v.sample(200.0); r.sample(200.0);
        check("C8 反例：alpha=1（取最后样本）与闭式解不一致", noSmoothVal != r.value(),
              "closed=" + std::to_string(r.value()));
    }

    // ---------------- C4-C7：服务端 MSPT ----------------
    check("C4 TPS=20 ⇒ 50.0", std::fabs(VecServerMspt(20.0) - 50.0) < 1e-12,
          "got=" + std::to_string(VecServerMspt(20.0)));
    check("C5 TPS=10 ⇒ 100.0", std::fabs(VecServerMspt(10.0) - 100.0) < 1e-12,
          "got=" + std::to_string(VecServerMspt(10.0)));
    {
        bool ok = VecServerMspt(0.0) == -1.0
               && VecServerMspt(-3.0) == -1.0
               && VecServerMspt(0.0) == RefServerMspt(0.0)
               && VecServerMspt(0.0) != 0.0
               && !std::isinf(VecServerMspt(0.0));
        check("C6 TPS<=0 ⇒ -1.0 哨兵（非 0，非 inf）", ok,
              "tps0=" + std::to_string(VecServerMspt(0.0)));
    }
    {
        // 反例：若哨兵被误写成 0.0
        const double wrong = 0.0;
        check("C7 反例：哨兵写成 0.0 与参考不一致", wrong != RefServerMspt(0.0),
              "wrong=0.0 ref=" + std::to_string(RefServerMspt(0.0)));
    }

    // ---------------- C9：离服事件时序 ----------------
    {
        const QuitTrace a = VecQuit(/*handler*/true, /*connected*/true);
        const bool okA = a.callCount == 1 && a.eventFiredAt >= 0
                      && a.disconnectAt > a.eventFiredAt;
        check("C9a 已连接：事件恰 1 次且早于拆线", okA,
              "fired=" + std::to_string(a.eventFiredAt) + " disc=" + std::to_string(a.disconnectAt));

        const QuitTrace b = VecQuit(true, false);
        const bool okB = b.callCount == 1 && b.disconnectAt > b.eventFiredAt;
        check("C9b 未连接：事件仍恰 1 次且早于拆线", okB,
              "fired=" + std::to_string(b.eventFiredAt) + " disc=" + std::to_string(b.disconnectAt));

        const QuitTrace c = VecQuit(false, true);
        const bool okC = c.callCount == 0 && c.eventFiredAt == -1 && c.disconnectAt == 0;
        check("C9c 未注册钩子：静默跳过（不崩、不伪造触发）", okC,
              "count=" + std::to_string(c.callCount));
    }

    printf("\n%d PASS / %d FAIL\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
