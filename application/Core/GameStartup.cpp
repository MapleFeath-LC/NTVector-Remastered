#include "GameStartup.h"

#include <atomic>
#include <chrono>
#include <string>
#include <thread>

#include "ConnectInstance.h"
#include "Logger.h"
#include "PluginManager.h"
#include "RpcSend.h"             // 与 McpRpcHandler 共用的 PyRpc 发送
#include "StartupParams.h"       // Params::extra_callbacks
#include "engine_wrapper.h"      // PythonEventEngine

namespace GameStartup {

using rpc::SendRpc;


bool HandleStartGame(ConnectInstance* session) {
    if (!session) return false;

    // 实现通道：`--impl=python` 覆盖面最大，直接交回 Python 真身。
    // `--no-extra-callbacks` 会关掉 ID 9 / 79 的原生回调注册，那时 proton.init()
    // 的职责（注册协议处理器）没有 C++ 承担者，接管会让 on_text / on_command_output
    // 静默消失 —— 因此也必须交回 Python 走完整流程，宁可少一次优化，不制造功能缺失。
    // ⚠ Params::impl 是唯一权威（extra_callbacks 由它派生，这里两者都判以杜绝
    //   将来某一处单独改动其中一项造成的半接管）。
    if (!Params::UseCpp() || !Params::extra_callbacks) {
        LOG(LOG_WARN, "[GameStartup] impl=", Params::UseCpp() ? "cpp" : "python",
            " extra_callbacks=", Params::extra_callbacks ? 1 : 0,
            "; delegating start_game to Python");
        return false;
    }

    // 1) ['e', [], None]
    SendRpc(session, mp_pack(GameStartupLogic::BuildAddonsReady()));
    // 2) ['SyncUsingMod', [[], '<uuid>', None, False, {}], None]
    SendRpc(session, mp_pack(GameStartupLogic::BuildSyncUsingMod()));

    // 3) proton.init() —— 由 CallbackManager::onText(9) / onIDCommandOutput(79) 承接

    // 4) load_all_plugins() + 5) start_watch() + 6) ModEventStartUp **不在这里做**，
    //    见 FinaliseSpawnPlugins()：StartGame 只是「世界初始化开始」，服务端此时还没把
    //    本客户端当成已进入世界；要等 PlayStatus(3) 与 ChunkRadiusUpdated 之后回
    //    ServerboundLoadingScreen(end) + SetLocalPlayerAsInitialised 才算收尾。
    //    这个窗口里让插件发聊天/指令会被判「尚未就绪在发包」，本服直接 reason=90 断开。

    // 兜底：万一服务端不发 PlayStatus(3) / ChunkRadiusUpdated，收尾永不发生，
    // 插件也就永不加载。这里起一个有界等待，超时后强制加载。
    SchedulePluginLoadFallback();

    LOG(LOG_INFO, "[GameStartup] start_game sequence completed (plugins deferred to spawn finalise)");
    return true;
}

// spawn 收尾完成后启动插件。
//
// 调用点：CallbackManager::tryFinaliseSpawn()，紧跟在
//   ServerboundLoadingScreen(end) + SetLocalPlayerAsInitialised{id}
// 两个包发出之后。此刻服务端已经认下本客户端，插件再做任何动作都不会被判成
// 「未初始化客户端发包」。
//
// 幂等：g_pluginsStarted 用 exchange 抢占，重连后的第二次收尾会直接返回。
// 兜底：服务端若不发 PlayStatus(3) 或 ChunkRadiusUpdated，收尾永远不会发生，
//       插件也就永远不加载 —— 由 SchedulePluginLoadFallback() 用定时器补上。
static std::atomic<bool> g_pluginsStarted{false};

bool FinaliseSpawnPlugins() {
    if (g_pluginsStarted.exchange(true, std::memory_order_acq_rel)) return false;

    // 交给后台线程：重插件（大模块 import、兼容层按需 pip 安装）会阻塞数秒，
    // 而本函数跑在收包线程上，卡住它等于卡住所有入站包（含心跳）。
    PluginManager::LoadAllPluginsAsync([]() {
        PythonEventEngine engine;
        engine.trigger("ModEventStartUp");
        LOG(LOG_INFO, "[GameStartup] plugins ready after spawn finalise (",
            PluginManager::LoadedPlugins().size(), ")");
    });
    LOG(LOG_INFO, "[GameStartup] plugin load started (spawn finalised)");
    return true;
}

// 兜底：spawn 收尾等的是 PlayStatus(3 PlayerSpawn) + ChunkRadiusUpdated 两件都到。
// 某些服务端（含本服的部分版本）不下发其中之一，收尾就永远不会发生，插件也就永不加载
// —— 表现为「连上了、但所有插件命令都没反应」，比断线更难查。
// 这里给一个有界等待：超时后无论收尾是否发生都启动插件。
//
// 等待时长取 12 秒：实测本服 StartGame -> spawn 收尾在 2~4 秒内完成，
// 留三倍余量；再长会明显拖慢「进服即用」的体感。
static const int kPluginFallbackMs = 12000;

void SchedulePluginLoadFallback() {
    std::thread([] {
        std::this_thread::sleep_for(std::chrono::milliseconds(kPluginFallbackMs));
        if (g_pluginsStarted.load(std::memory_order_acquire)) return;   // 正常路径已经加载过了
        LOG(LOG_WARN, "[GameStartup] spawn finalise not seen within ", kPluginFallbackMs,
            "ms; loading plugins anyway (fallback)");
        FinaliseSpawnPlugins();
    }).detach();
}

} // namespace GameStartup
