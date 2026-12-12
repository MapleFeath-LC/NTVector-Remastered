// Python 侧的 `tools` 通用模块（pybind11）。
//
// ⚠ 本模块只做「Python 适配层」，实现一律下沉到非 Python 层，禁止在 m.def 的 lambda 里
// ⚠ 网络域的硬约束（照 Network/NetworkLink 的既有结论）：全部取 SLikeNet **被动**统计，
// ⚠ 本模块名会**抢占** sys.modules['tools']：调用方 `import tools` 拿到的一律是它。
// （完整说明见 _comment_backup 同名文件）
#include <pybind11/pybind11.h>

#include <memory>
#include <string>
#include <cmath>              // std::round（TPS 四舍五入到 1 位小数）

#include "ClientInstance.h"   // g_connection_snapshot() / g_client_instance / LocalPlayer
#include "LinkStats.h"
#include "NeoLib.h"           // GetClientIsFlying / GetClientDimension（[fly] 域）、
                              // NeoGetServerTps / NeoGetServerMspt（[tps] 域）
#include "StartupParams.h"    // Params::pos_sync / pos_gravity（[pos] 域）、fly_*（[fly] 域）
#include "StringSplitUtils.h" // ParseGameRawText（[text] 域）

namespace py = pybind11;

namespace {

// 取一份链路报告。未连接（含客户端实例尚未建立 / 已断开并释放）时不是返回 None，
// 而是给一份结构完整的「未连接」报告 —— 调用方不必再分两种情况处理，
// 本地队列与包计数在未连接状态下同样有意义。
linkstats::Report makeLinkReport() {
    std::shared_ptr<ConnectInstance> conn = g_connection_snapshot();
    if (!conn) {
        linkstats::Report r;
        r.platform = linkstats::PlatformName();
        r.state = "not_connected";
        r.error = "客户端实例尚未就绪";
        r.ok = true;   // 采样本身是成功的：状态如实为「未连接」
        return r;
    }
    return conn->getLinkReport();
}

// 字段名与 JSON 输出（FormatJson）逐字一致，便于「插件存 dict、运维拿 JSON」两侧对账。
py::dict linkReportToDict(const linkstats::Report& r) {
    const linkstats::Sample& s = r.sample;

    py::dict latency;
    latency["last_ms"] = s.rttLastMs;
    latency["avg_ms"] = s.rttAvgMs;
    latency["lowest_ms"] = s.rttLowestMs;

    py::dict loss;
    loss["last_second_percent"] = s.lossLastSecond * 100.0;
    loss["total_percent"] = s.lossTotal * 100.0;

    py::dict throughput;
    throughput["up_payload_bytes_per_sec"] = s.upPayloadBps;
    throughput["down_payload_bytes_per_sec"] = s.downPayloadBps;
    throughput["up_wire_bytes_per_sec"] = s.upWireBps;
    throughput["down_wire_bytes_per_sec"] = s.downWireBps;
    throughput["resent_bytes_per_sec"] = s.resentBps;

    py::dict sendBuffer;
    sendBuffer["bytes"] = s.bytesInSendBuffer;
    sendBuffer["resend_bytes"] = s.bytesInResendBuffer;
    sendBuffer["resend_messages"] = s.messagesInResendBuffer;
    sendBuffer["congestion_limited"] = s.limitedByCongestionControl;
    sendBuffer["congestion_limit_bytes_per_sec"] = s.bpsLimitByCongestionControl;
    sendBuffer["bandwidth_limited"] = s.limitedByOutgoingBandwidthLimit;
    sendBuffer["bandwidth_limit_bytes_per_sec"] = s.bpsLimitByOutgoingBandwidthLimit;

    py::dict localQueue;
    localQueue["bytes"] = s.localQueuedBytes;
    localQueue["segments"] = s.localQueuedSegments;
    localQueue["backpressure_timeouts"] = s.localBackpressureTimeouts;

    py::dict packets;
    packets["sent"] = s.packetsSent;
    packets["received"] = s.packetsReceived;

    py::dict out;
    out["ok"] = r.ok;
    out["platform"] = r.platform;
    out["timestamp"] = linkstats::LocalTimestamp();
    out["state"] = r.state;
    out["target"] = r.target;
    out["error"] = r.error;
    out["connected"] = s.connected;
    out["uptime_sec"] = s.uptimeSec;
    out["latency"] = latency;
    out["loss"] = loss;
    out["throughput"] = throughput;
    out["send_buffer"] = sendBuffer;
    out["local_queue"] = localQueue;
    out["packets"] = packets;
    return out;
}

// 规格来源 = prism-toolbox-bot 的 Fly API（**外部仓库**内 bot-apk/fly.go + docs/04-fly-api.md，
// 非本工程 docs/）。
// ⚠ 不重复实现已有能力（用户裁定：底层已有等价的就不加）：
// （完整说明见 _comment_backup 同名文件）

// 取本地玩家（未连接 / 未进游戏时返回 nullptr）。
// 持 GIL 的 Python 线程读 g_client_instance 裸指针是许可的 —— 见 ClientInstance.h
// 对裸指针安全前提的说明（调用方是持 GIL 的 Python 线程即可）。
LocalPlayer* flyLocalPlayer() {
    ClientInstance* ci = g_client_instance;
    if (!ci) return nullptr;
    return ci->getLocalPlayer();
}

// 打开/关闭飞行层，并同步「周期性 PlayerAuthInput 是否在跑」。
// 为什么需要后者：默认启动配置里心跳是**不跑**的（ClientInstance::BaseTick 里
// 只有 m_source_auth_input 为真才调 TickHandles，而它仅在 --auto_auth_input 时置位）。
// 飞行标志与 MoveVector 全靠这个心跳承载，所以打开飞行层必须把心跳也打开；
// 关闭时只在「本来就是本模块打开的」情况下才恢复，绝不替用户关掉 --auto_auth_input。
void flyApplyEnabled(bool on) {
    ClientInstance* ci = g_client_instance;
    if (ci) {
        if (on) {
            if (!ci->GetSourceAuthInput()) {
                ci->SetSourceAuthInput(true);
                Params::fly_heartbeat_owned = !Params::AutoAuthInput;
            }
        } else if (Params::fly_heartbeat_owned) {
            ci->SetSourceAuthInput(false);
            Params::fly_heartbeat_owned = false;
        }
    }
    Params::fly_enabled = on;
}

// 一次跳跃/潜行的自动松开时长：4 tick × 50ms = 200ms，与 fly.go 的 Jump() 一致。
// 唯一来源 = LocalPlayer.h 的 TickTiming（engine.get_one_shot_ticks / get_tick_ms 读同一份）。
constexpr int kFlyOneShotTicks = TickTiming::kOneShotTicks;

}  // namespace

PYBIND11_MODULE(tools, m) {

    m.doc() = "通用能力/运行时查询模块（网络链路、运行环境…）。\n"
              "网络域取的是本客户端与当前所连游戏服务端之间的真实链路，"
              "只读 SLikeNet 被动统计，不向对端发送任何应用层探测包；"
              "实现与命令行 `Program --netcheck` 共用，因此数值口径完全一致。\n"
              "未连接时各函数返回结构完整的「未连接」结果（不返回 None、不抛异常）。\n"
              "[pos] 域的 pos_sync / pos_gravity 是本地玩家上报行为的运行时开关："
              "不带参数查询、带 True/False 切换，立即生效、不需要重连。\n"
              "[fly] 域的 fly_* 把飞行与持续移动叠加到既有的 50ms 心跳 PlayerAuthInput 上"
              "（飞行位 / MoveVector / 朝向 / 起降手势），总开关 fly_enable 默认关，"
              "关闭时出站包与升级前逐字节一致。\n"
              "[quit] 域的 quit_game / quit_status 模拟一次完整的客户端离服流程"
              "（触发 on_quit_game -> 发 packet_disconnect(5) -> 等 flush -> 拆连接），"
              "与 engine.disconnect() 的「就地拆线」不同，服务端会走玩家主动离开分支。\n"
              "[tps] 域的 tps() 未算出时返回字符串 \"未完成计算\"（而非 0.0）；"
              "mspt() 给出本机 tick 耗时与服务端 1000/TPS 两个量纲，各耗时字段保留 2 位小数。\n"
              "[text] 域的 parse_raw_text() 把游戏下发的 rawtext JSON 转成纯文本，"
              "解析失败时原样返回入参（不抛异常）。";

    // ---------------- [net] 网络链路 ----------------

    m.def("net_latency",
          []() { return makeLinkReport().sample.rttLastMs; },
          "当前往返延迟（毫秒，int）。未连接或尚无样本时为 -1。");

    m.def("net_connected",
          []() { return makeLinkReport().sample.connected; },
          "当前是否已与游戏服务端建立连接（bool）。");

    m.def("net_snapshot",
          []() { return linkReportToDict(makeLinkReport()); },
          "取完整链路快照（dict）：latency / loss / throughput / send_buffer / "
          "local_queue / packets。键名与 net_report(as_json=True) 的 JSON 键逐字一致。");

    m.def("net_report",
        [](bool asJson) {
            const linkstats::Report r = makeLinkReport();
            return asJson ? linkstats::FormatJson(r) : linkstats::FormatText(r);
        },
        py::arg("as_json") = false,
        "取链路报告：默认人类可读多行文本，as_json=True 给单行 JSON（便于落盘/上报）。");

    m.def("tps",
          []() -> py::object {
              // 0 = 未完成计算（从未收到 SetTime(10)，或已断开 / 窗口被重置）。
              // 返回字符串 "未完成计算" 而不是 0.0：调用方拿到 0.0 会当成
              // 「服务端完全卡死」，而实际只是「样本还没攒够」——这两件事必须分开。
              // 语义与 Minecraft 服务端控制台一致（未算出时显示 N/A 而非 0）。
              // 值 = **1 秒滑动窗口 TPS**（高精度主值，比旧的单间隔瞬时值抗抖动）。
              // 四舍五入到 1 位小数：展示友好；双精度浮点本身已远超协议可提供的精度。
              const double v = NeoGetServerTps();
              if (v <= 0.0) return py::str("未完成计算");
              return py::cast(std::round(v * 10.0) / 10.0);
          },
          "服务端实时 TPS（float；**未完成计算时返回字符串 \"未完成计算\"**）。\n"
          "高精度口径：由 SetTime(10) 包时间戳按 1 秒滑动窗口整体相除推算\n"
          "（Δ服务端刻 / Δ真实时间秒），上限 20，抗网络抖动。\n"
          "返回类型二选一，调用方用 isinstance(v, (int, float)) 判别：\n"
          "  * float —— 已算出（0 < v <= 20）\n"
          "  * str   —— 尚未算出（从未收到 SetTime、窗口被重置或已断开）\n"
          "⚠ 不返回 0.0：0.0 会被误读成「服务端完全卡死」，与「样本不足」混淆。\n"
          "要最新瞬时值/EWMA/min/max 等多口径用 tps_detail()；判 tick 耗时用 mspt()。");

    m.def("tps_detail",
          []() -> py::dict {
              // 高精度多口径快照（各字段含义）：
              //   ready   —— 窗口值是否已算出
              //   instant —— 相邻两个 SetTime 的单间隔 TPS（最新瞬间，抖动大）
              //   window  —— 1s 滑动窗口 TPS（高精度主值）
              //   ewma    —— window 的 EWMA(1/8)，最平滑
              //   min/max —— 窗口内 instant 的极值（抖动区间）
              // 未算出时数值字段全为 0.0（不返回 -1，配合 ready 判别）。
              NeoServerTpsReport r;
              NeoGetServerTpsReport(r);
              // 所有 TPS 口径统一四舍五入到 1 位小数（与 tps() 一致；0.0 保持 0.0）。
              auto r1 = [](double x) { return (x == 0.0) ? 0.0 : std::round(x * 10.0) / 10.0; };
              py::dict d;
              d["ready"]   = r.ready;
              d["instant"] = r1(r.instant);
              d["window"]  = r1(r.window);
              d["ewma"]    = r1(r.ewma);
              d["min"]     = r1(r.min);
              d["max"]     = r1(r.max);
              // 长窗口平均：1 / 5 / 10 分钟（未覆盖整个窗口时 ready=False、值为 0）
              d["avg_1m"]        = r1(r.avg_1m.tps);
              d["avg_5m"]        = r1(r.avg_5m.tps);
              d["avg_10m"]       = r1(r.avg_10m.tps);
              d["avg_1m_ready"]  = r.avg_1m.ready;
              d["avg_5m_ready"]  = r.avg_5m.ready;
              d["avg_10m_ready"] = r.avg_10m.ready;
              d["target"]  = 20.0;
              return d;
          },
          "服务端 TPS 高精度多口径（dict）：\n"
          "  ready   —— 窗口值是否已算出（False 时数值字段全 0）\n"
          "  instant —— 单间隔瞬时 TPS（相邻两 SetTime，反映最新瞬间，抖动大）\n"
          "  window  —— 1 秒滑动窗口 TPS（高精度主值，抗网络抖动）\n"
          "  ewma    —— window 的指数加权平均（alpha=1/8，最平滑）\n"
          "  min/max —— 窗口内 instant 的最小/最大（抖动区间；max 即峰值 TPS）\n"
          "  avg_1m / avg_5m / avg_10m —— 1 / 5 / 10 分钟窗口平均 TPS\n"
          "  avg_*_ready —— 对应长窗口的采样跨度是否已覆盖整个窗口\n"
          "  target  —— 理论峰值 20.0\n"
          "全部 clamp 到 40（防计时毛刺；正常 Bedrock 0~40，钳 20 会抹掉富余信号）。\n"
          "服务端重启/刻计数回绕后窗口重建，ready 会短暂回 False（长窗口同步清零）。");

    m.def("mspt",
          []() -> py::dict {
              // 服务端每刻耗时（1000 / 服务端 TPS 各口径）。
              // 执行耗时）—— MSPT 只保留服务端计算，调用方不再需要分辨两个量纲。
              // 新增 1 / 5 / 10 分钟长窗口平均（server_ms_avg_*）。
              // 所有耗时字段统一四舍五入到 2 位小数：展示友好，且双精度浮点本身
              // 已远超协议可提供的精度（-1 哨兵保持 -1.0，0.0 保持 0.0）。
              py::dict d;
              auto r2 = [](double x) { return std::round(x * 100.0) / 100.0; };

              // 服务端每刻耗时（1000 / 服务端 TPS；未就绪 = -1）
              NeoServerTpsReport r;
              NeoGetServerTpsReport(r);
              auto msOf = [](double tps) -> double {          // TPS 口径→MS 口径
                  return (tps > 0.0) ? (1000.0 / tps) : -1.0;
              };
              const double server = NeoGetServerMspt();       // 1s 窗口口径（主值）
              d["ok"]                = r.ready;               // 服务端 MSPT 是否已算出
              d["server_ms"]         = r2(server);            // 窗口口径（主值）
              d["server_ready"]      = r.ready;
              d["server_ms_instant"] = r2(msOf(r.instant));   // 单间隔口径
              d["server_ms_ewma"]    = r2(msOf(r.ewma));      // 最平滑口径
              // 注意极值方向：TPS 最小 ⇒ MSPT 最大
              d["server_ms_min"]     = r2(msOf(r.max));       // 最快刻
              d["server_ms_max"]     = r2(msOf(r.min));       // 最慢刻
              // 长窗口平均（1 / 5 / 10 分钟）：mspt = 1000 / 该窗口平均 TPS
              // （数学恒等：平均 ms/刻 = 窗口总毫秒 / 总刻数）
              d["server_ms_avg_1m"]  = r2(r.avg_1m.ready  ? r.avg_1m.mspt  : -1.0);
              d["server_ms_avg_5m"]  = r2(r.avg_5m.ready  ? r.avg_5m.mspt  : -1.0);
              d["server_ms_avg_10m"] = r2(r.avg_10m.ready ? r.avg_10m.mspt : -1.0);
              d["avg_1m_ready"]      = r.avg_1m.ready;
              d["avg_5m_ready"]      = r.avg_5m.ready;
              d["avg_10m_ready"]     = r.avg_10m.ready;
              d["target_ms"]         = 50.0;                  // 20 TPS 的理论基准
              return d;
          },
          "取 MSPT（毫秒每刻，dict）。第 101 轮起**只含服务端口径**\n"
          "（原 local_ms 本机心跳间隔、work_* 本机纯 tick 耗时已删除）：\n"
          "  服务端每刻耗时（1000 / 服务端 TPS，-1 = 未完成计算）：\n"
          "  server_ms         —— 1s 窗口口径（主值）\n"
          "  server_ms_instant —— 单间隔口径；server_ms_ewma —— 最平滑口径\n"
          "  server_ms_min/max —— 最快/最慢刻（与 TPS 极值方向相反）\n"
          "  server_ms_avg_1m / _5m / _10m —— 1 / 5 / 10 分钟窗口平均 MSPT\n"
          "  server_ready / avg_*_ready —— 对应窗口是否已算出（未算出 = -1）\n"
          "  ok —— 服务端 MSPT 是否可用（= server_ready）；target_ms —— 理论基准 50.0。\n"
          "⚠ TPS 钳位上限 40，故服务端 MSPT 下限恒 25：比 40 TPS 更快测不出来。\n"
          "  MSPT < 50 表示服务端有富余（跑得比基准 20 TPS 更快）。\n"
          "所有耗时字段统一四舍五入到 2 位小数；-1.0 = 未完成计算，原样保留。");

    // ---------------- [sys] 运行环境 ----------------

    m.def("platform", &linkstats::PlatformName,
          "返回运行平台标签：Windows / Linux / Termux(Android)。");

    // ---------------- [text] 文本工具 ----------------

    m.def("parse_raw_text",
          [](const std::string& raw) { return StringSplitUtils::ParseGameRawText(raw); },
          py::arg("raw"),
          "把游戏下发的 rawtext JSON 转成纯文本（str）。\n"
          "服务端 Text 包在 rawtext 形态时载荷形如：\n"
          "  {\"rawtext\":[{\"text\":\"hi\"},{\"translate\":\"chat.type.text\",\"with\":{...}}]}\n"
          "插件要读聊天内容时用本函数取纯文本，不必自己解 JSON。\n"
          "契约：\n"
          "  * text      -> 直接取出该字符串\n"
          "  * translate -> 本工程**不内置语言包**，保守降级为「key + 空格连接的 with 参数」\n"
          "                 （例 \"chat.type.text A hi\"），**绝不臆造译文**。\n"
          "  * 解析失败 / 不是 rawtext 结构 -> **原样返回入参**（不抛异常），\n"
          "                 保证调用方至少不丢东西。\n"
          "  * 嵌套深度上限 8 层，防畸形载荷耗尽栈。");

    // 两个开关都只改「我方发给服务端的内容」，不碰服务端下发的解析与本地状态存储，
    // 因此可随时切换、无需重连/重进游戏。
    // 并发：读侧是 tick 线程（runLoopAuthInput）与 Python 线程（move / add_head_*），写侧只有
    // 本模块；对象都是单个 bool，良性竞争（同类 Params::logger），故裸 static 不加锁。
    // ⚠ 约定：不带参数 = 查询，带 True/False = 切换；不会自我取反，`tools.pos_sync`（只取值）
    //   什么都不做 —— 想关掉必须显式传 False。

    m.def("pos_sync",
          [](py::object enabled) -> bool {
              if (!enabled.is_none()) {
                  Params::pos_sync = py::cast<bool>(enabled);
              }
              return Params::pos_sync;
          },
          py::arg("enabled") = py::none(),
          "位置回推开关（bool）。\n"
          "不带参数 = 查询当前值；传 True/False = 切换并返回切换后的值。\n"
          "只控制「服务端给出新位置之后，我方当场把位置推回服务端」这两处：\n"
          "  * Respawn        state=1 (ReadyToSpawn)\n"
          "  * MovePlayer     mode=teleport\n"
          "默认 True —— 第 58 轮已验证可用的「重生后不再停在死亡位置」就靠它。\n"
          "关掉即退回改造前的行为（只写本地状态、不推送），仅供排查用。\n"
          "注意：MovePlayer 的包体线格式修正与两套本地存储的双写**不受**本开关控制。\n"
          "立即生效，不需要重连。");

    m.def("pos_gravity",
          [](py::object enabled) -> bool {
              if (!enabled.is_none()) {
                  Params::pos_gravity = py::cast<bool>(enabled);
              }
              return Params::pos_gravity;
          },
          py::arg("enabled") = py::none(),
          "落地状态「如实上报」开关（bool）。\n"
          "不带参数 = 查询当前值；传 True/False = 切换并返回切换后的值。\n"
          "打开后，出站 PlayerAuthInput.isOnGround 与 MovePlayer.OnGround 不再恒写 true，\n"
          "而是回填服务端下发的真实 on_ground（记录在 LocalPlayer::onGround，来源为\n"
          "MovePlayer 与 CorrectPlayerMovePrediction），把「机器人该不该下落」交还服务端判定。\n"
          "关闭时保持历史行为：每包都告诉服务端「我站在地上」，服务端因此不会施加重力，\n"
          "机器人会悬在空中不掉落 —— 这就是本开关要解决的问题。\n"
          "默认 False（对已达标的现有行为零影响）。立即生效，不需要重连。");

    // 全部都是「只改我方发给服务端的内容」，不动服务端下发的解析，也不改本地位置/朝向的
    // 权威语义，因此可随时切换、无需重连/重进游戏。
    // ⚠ 总开关默认关：关闭时 runLoopAuthInput 完全不进 applyFlyInput()，出站 PlayerAuthInput
    //   与改造前逐字节一致 ⇒ 升级对既有插件零行为变化，直到显式 fly_enable(True)。
    // ⚠ 飞行标志与 MoveVector 靠周期性 PlayerAuthInput 承载，而默认配置下那条心跳不跑
    //   （仅 --auto_auth_input）；fly_enable(True) 自行打开，False 时只在「本来就是本模块打开」时恢复。

    m.def("fly_enable",
          [](py::object enabled) -> bool {
              if (!enabled.is_none()) {
                  flyApplyEnabled(py::cast<bool>(enabled));
              }
              return Params::fly_enabled.load(std::memory_order_acquire);
          },
          py::arg("enabled") = py::none(),
          "飞行/移动输入层总开关（bool）。\n"
          "不带参数 = 查询当前值；传 True/False = 切换并返回切换后的值（不自我取反）。\n"
          "打开时会顺带确保周期性 PlayerAuthInput 心跳在跑（飞行标志与 MoveVector\n"
          "都靠它承载）；关闭时若心跳是本模块打开的，会一并恢复原状。\n"
          "默认 False —— 关闭时出站 PlayerAuthInput 与升级前逐字节一致。\n"
          "立即生效，不需要重连。");

    m.def("fly_status",
          []() -> py::dict {
              py::dict d;
              LocalPlayer* lp = flyLocalPlayer();
              const LocalPlayerSnapshot s = lp ? lp->GetSnapshot()
                                               : LocalPlayerSnapshot{};
              const FlyState f = lp ? lp->FlySnapshot() : FlyState{};
              ClientInstance* ci = g_client_instance;
              d["ok"] = (lp != nullptr);
              d["enabled"] = Params::fly_enabled.load(std::memory_order_acquire);
              d["heartbeat"] = ci ? ci->GetSourceAuthInput() : false;
              d["heartbeat_owned"] = Params::fly_heartbeat_owned.load(std::memory_order_acquire);
              d["requested"] = f.requested;
              // 服务端确认的能力位（UpdateAbilities(187) 的 AB_FLYING）。
              // 与 requested 分开给出：前者是服务端权威，后者是我方意图。
              d["flying"] = GetClientIsFlying() != 0;
              d["on_ground"] = s.onGround;
              d["x"] = s.position.x;
              d["y"] = s.position.y;
              d["z"] = s.position.z;
              d["pitch"] = s.headRotation.x;
              d["yaw"] = s.headRotation.y;
              d["head_yaw"] = s.headYaw;
              d["dimension"] = GetClientDimension();
              d["moving"] = (f.moveFlags != 0 || f.moveVec.x != 0.0f || f.moveVec.y != 0.0f);
              d["move_x"] = f.moveVec.x;
              d["move_y"] = f.moveVec.y;
              d["hold_jump"] = f.holdJump;
              d["hold_sneak"] = f.holdSneak;
              d["rotating"] = f.rotateActive;
              d["gesture_step"] = f.gestureStep;
              d["raw_flags_mode"] = Params::fly_raw_flags_mode;
              return d;
          },
          "取飞行/移动层与本地玩家的完整状态（dict）。未连接/未进游戏时 ok=False，\n"
          "其余字段给出结构完整的默认值（不返回 None）。\n"
          "键：ok / enabled / heartbeat / heartbeat_owned / requested / flying /\n"
          "    on_ground / x / y / z / pitch / yaw / head_yaw / dimension /\n"
          "    moving / move_x / move_y / hold_jump / hold_sneak / rotating /\n"
          "    gesture_step / raw_flags_mode。");

    m.def("fly_start",
          []() -> bool {
              // 自动打开总开关：否则这个调用什么都没发生，对调用方是个隐形陷阱。
              if (!Params::fly_enabled) flyApplyEnabled(true);
              LocalPlayer* lp = flyLocalPlayer();
              if (!lp) return false;
              lp->FlySetRequested(true);
              lp->FlyArmGesture((int)START_FLYING);
              return true;
          },
          "起飞（bool：false = 尚未进游戏/未连接）。\n"
          "机制 = 「双击跳」手势：连续 3 个心跳（各 300ms）依次发\n"
          "  {jump_down+jumping}、{jump_down+jumping}、{释放}，并同时带 START_FLYING(42)；\n"
          "第一步按下的瞬间就带 START_FLYING —— 关键在**两次跳跃之间隔开 ~300ms**，\n"
          "否则服务端把第一次当成普通跳跃、翻不了飞行状态。\n"
          "之后每个心跳持续带 START_FLYING，防止 UpdateAbilities 覆盖后飞行态被取消。\n"
          "会自动打开飞行层总开关（等价于先调 fly_enable(True)）。");

    m.def("fly_stop",
          []() -> bool {
              LocalPlayer* lp = flyLocalPlayer();
              if (!lp) return false;
              lp->FlySetRequested(false);
              lp->FlyArmGesture((int)STOP_FLYING);
              return true;
          },
          "降落（bool：false = 尚未进游戏/未连接）。\n"
          "与 fly_start 同一套手势，只是把飞行标志换成 STOP_FLYING(43)。\n"
          "不会自动关闭飞行层总开关（后续可能还要移动/旋转），要停就调 fly_enable(False)。\n"
          "⚠ 走的是 PlayerAuthInput 输入位通道；若想走 PlayerAction 通道，用 prism.bot_fly(False)。");

    m.def("fly_move",
          [](double dx, double dy, double dz) {
              LocalPlayer* lp = flyLocalPlayer();
              if (!lp) return;
              unsigned int flags = 0;
              // 方向位：与 fly.go::StartMoveDirection 逐项一致
              if (dx < -0.5)      flags |= (1u << LEFT);
              else if (dx > 0.5)  flags |= (1u << RIGHT);
              if (dz < -0.5)      flags |= (1u << UP);     // dz=-1 = 前进
              else if (dz > 0.5)  flags |= (1u << DOWN);   // dz=+1 = 后退
              if (dy > 0.5)       flags |= (1u << WANT_UP);
              else if (dy < -0.5) flags |= (1u << WANT_DOWN);
              // MoveVector：X=左右、Y=前后（+Y 为前）。前端约定 dz=-1 为前进，
              // 所以映射成 {dx, -dz} -> 前进得到 {0, +1}。
              lp->FlySetMove(flags, Vec2{ (float)dx, (float)-dz });
          },
          py::arg("dx"), py::arg("dy"), py::arg("dz"),
          "开始朝 (dx, dy, dz) 持续移动（dx 左负右正；dz 前负后正；dy 上正下负）。\n"
          "做法：每 tick 的心跳带对应方向位 + MoveVector，服务端像处理真实玩家输入那样\n"
          "驱动移动；位置仍由服务端回传，本地不模拟步进（避免显示坐标漂移）。\n"
          "停止用 fly_move(0, 0, 0)（或先 fly_enable(False)）。\n"
          "⚠ 与 prism.stop_move() 的关系：后者只清 LocalPlayer 的移动位与 MoveVector，\n"
          "   并不清本层状态 —— 本层开着时下一个心跳会把方向加回来。");

    m.def("fly_jump",
          [](bool hold) {
              LocalPlayer* lp = flyLocalPlayer();
              if (!lp) return;
              const FlyState f = lp->FlySnapshot();
              lp->FlySetHeld(true, f.holdSneak,
                             hold ? 0 : kFlyOneShotTicks,
                             f.holdSneak ? f.sneakReleaseTicks : 0);
          },
          py::arg("hold") = false,
          "跳跃 / 上升（按是否在飞自动分流）。\n"
          "飞行中 = 上升（WantUp+Ascend）；地面上 = 真跳跃（Jumping+JumpDown）。\n"
          "hold=False（默认）: 按 200ms 后自动松开（一次按键）；\n"
          "hold=True        : 一直按住，直到 fly_jump(False) 或 fly_enable(False)。");

    m.def("fly_down",
          [](bool hold) {
              LocalPlayer* lp = flyLocalPlayer();
              if (!lp) return;
              const FlyState f = lp->FlySnapshot();
              lp->FlySetHeld(f.holdJump, true,
                             f.holdJump ? f.jumpReleaseTicks : 0,
                             hold ? 0 : kFlyOneShotTicks);
          },
          py::arg("hold") = false,
          "下降 / 潜行（按是否在飞自动分流）。\n"
          "飞行中 = 下降（WantDown+Descend）；地面上 = 潜行（StartSneaking+Sneaking+SneakDown）。\n"
          "hold=False（默认）: 按 200ms 后自动松开；hold=True: 一直按住。\n"
          "松开的那一帧会额外补一次 StopSneaking —— 只撤掉 Sneaking 位，\n"
          "服务端在创造模式下未必解除潜行态（fly.go 的 SneakStop 同样处理）。");

    m.def("fly_rotate",
          [](double pitch, double yaw, double seconds) {
              LocalPlayer* lp = flyLocalPlayer();
              if (!lp) return;
              // 以 50ms 心跳为单位换算步数；<=1（含 <=0 与 NaN）退化为 1 tick（当帧到位）。
              // ⚠ 必须先夹范围再转 int：seconds 为 NaN/inf/极大值时 (int) 转换是 UB
              //   （典型实现返回 INT_MIN，插值逻辑随之异常）。
              double rawSteps = seconds / 0.05;
              if (!(rawSteps >= 1.0)) rawSteps = 1.0;      // NaN 与 <1 一并归一到 1
              else if (rawSteps > 1.0e6) rawSteps = 1.0e6; // 上限 ~13.9h@20tps，防 int 溢出
              int steps = (int)rawSteps;
              lp->FlyBeginRotate((float)pitch, (float)yaw, steps);
          },
          py::arg("pitch"), py::arg("yaw"), py::arg("seconds") = 0.5,
          "在 seconds 秒内把视角平滑插值到 (pitch, yaw)。\n"
          "俯仰角会被夹到 [-90, 90]；偏航角走**最短路径**（350°->10° 不会倒退 340°）。\n"
          "插值在 tick 消费者里做（不新开线程），到位后把最终角度写进权威朝向，\n"
          "所以旋转结束后朝向保持。连续调用会从当前半途角度接着走。\n"
          "想要立即到位（无平滑）用 prism.rotate(pitch, yaw)。");

    m.def("fly_raw_flags",
          [](py::object mode) -> int {
              if (!mode.is_none()) {
                  int v = py::cast<int>(mode);
                  if (v < 0 || v > 2) v = 0;
                  Params::fly_raw_flags_mode = v;
              }
              return Params::fly_raw_flags_mode;
          },
          py::arg("mode") = py::none(),
          "起降手势里 `*_raw` 镜像位的编号口径（int）。\n"
          "不带参数 = 查询；传值 = 设置并返回新值。\n"
          "  0 = 关闭（默认）—— 只发官方表与网易表**一致**的位（<45），不发镜像位\n"
          "  1 = 网易 / FFM / pre-transfer 口径（jump_released_raw=60 … sneak_current_raw=65）\n"
          "  2 = 官方 1.21.120 协议 JSON 口径（jump_released_raw=59 … sneak_current_raw=64）\n"
          "为什么默认 0：两套表从 45 起相差 1（网易侧多一个 unknown 位），且缺现场证据\n"
          "判定目标服务端属于哪一套。发错镜像位不会报错，服务端会把**另一个有意义的\n"
          "标志**当真 —— 属于静默改变输入语义，所以宁可先不发。\n"
          "如确认了服务端口径，可在这里切到 1 或 2 复现 fly.go 的完整位组合。");

    // 与 engine.disconnect() / client_instance.disconnect() 的区别：
    //   那两个是「就地拆线」—— 直接关掉 RakNet 连接，服务端看到的是**连接异常中断**
    // ⚠ 本函数**不退出进程**。要结束整个进程（含启动器/插件循环）请用 engine.exit()。
    //   而 engine.exit() 走的是 exit(EXIT_SUCCESS)，不可逆 —— 两者不能合并。
    // hide_disconnect_reason 的口径（取 FFM）：message 为空 => hide=true =>
    // flush 等待：prism 用固定 time.Sleep(300ms)，本工程**不能**照抄 ——
// （完整说明见 _comment_backup 同名文件）

    m.def("quit_game",
          [](const std::string& message, int flushTimeoutMs) -> bool {
              ClientInstance* ci = g_client_instance;
              // 未连接时 ci 为 nullptr，本函数直接返回 False（不抛异常 —— 与
              // [net]/[pos] 两域「未就绪给完整默认值」的约定一致）。
              // ⚠ 无实例时 on_quit_game **不会**触发：事件由
              //   ClientInstance::quitGame 发出，而无实例连它都调不到。
              //   这与「拆线前通知一次」不冲突 —— 那一分支只在有实例时才存在。
              if (!ci) return false;
              // GIL 说明：本函数不释放 GIL。quitGame() 内部的 flush 等待是**有界**的
              // （最坏 flushTimeoutMs 毫秒），且 WritePacket 的背压等待同样有界，
              // 因此不存在「无界阻塞解释器」的风险；换来的是不必处理
              // 「释放 GIL 期间 g_client_instance 被别的线程 delete」这一竞态。
              return ci->quitGame(message, flushTimeoutMs);
          },
          py::arg("message") = "",
          py::arg("flush_timeout_ms") = 500,
          "优雅离服：触发 on_quit_game 事件 -> 发 packet_disconnect(5) -> 等发送缓冲空 -> 拆连接（bool）。\n"
          "true = 至少发出了离服包；false = 当时未连接（只做了本地清理，一个包都没发）。\n"
          "\n"
          "参数：\n"
          "  message          —— 断开原因文本。**空串（默认）= 客户端不弹断开屏、直接回服务器\n"
          "                      列表**（hide_disconnect_reason=true）；非空则显示在断开屏上。\n"
          "  flush_timeout_ms —— 等待发送缓冲清空的上限（毫秒，默认 500）。传 0 = 不等待。\n"
          "\n"
          "触发的事件 on_quit_game(message: str, ok: bool)：\n"
          "  在拆线**之前**触发，故插件仍可读 tools.net_snapshot()/quit_status() 拿离服前现场。\n"
          "  message = 本次传的原因文本；\n"
          "  ok      = true 表示当时有连接、离服包已发出；false = 当时未连接（只做清理）。\n"
          "  纯通知 —— 本函数不检查监听者的返回值，插件的处理不影响离服是否执行。\n"
          "  ⚠ 事件由 ClientInstance::quitGame 统一发出，因此三个等价入口\n"
          "    （tools.quit_game / engine.quit / prism.quit）都会触发，行为一致。\n"
          "  ⚠ 客户端实例尚未建立（g_client_instance 为空）时事件**不会**触发 ——\n"
          "    无实例连 quitGame 都调不到；此时本函数直接返回 False。\n"
          "\n"
          "本函数幂等、线程安全：重复调用等价于再调一次 disconnect()。\n"
          "⚠ 不退出进程 —— 要结束进程请另行调用 engine.exit()。\n"
          "等价入口：prism.quit(\"…\")  与  engine.quit(\"…\")（同一实现，参数形式略有不同）。");

    m.def("quit_status",
          []() -> py::dict {
              py::dict d;
              std::shared_ptr<ConnectInstance> conn = g_connection_snapshot();
              d["connected"] = (conn != nullptr);
              d["pending_send"] = conn ? conn->hasPendingSendData() : false;
              return d;
          },
          "离服前后可观察的状态（dict）：connected（是否仍有连接对象）/ "
          "pending_send（发送缓冲是否还有待发送字节）。\n"
          "用途：quit_game() 之后确认拆线已生效（connected=False）、或排查 flush 是否超时\n"
          "（返回 True 后 pending_send 仍为 True = 上次是超时兜底拆的线）。");
}
