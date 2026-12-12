#pragma once
//  GameStartup —— 客户端「进入游戏」的启动编排（C++ 实现）
//  真身：部署侧 `source/init.py` 的

#include <string>

#include "MsgPackCompat.h"     // Core/MsgPackCompat.h：MpValue / mp_pack

class ConnectInstance;

namespace GameStartupLogic {

// 真身 `['e', [], None]`
inline MpValue BuildAddonsReady() {
    MpValue root = MpValue::make_array();
    root.push(MpValue::make_str("e"));
    root.push(MpValue::make_array());
    root.push(MpValue::make_nil());
    return root;
}

// 真身 `['SyncUsingMod', [[], 'c18e65aa-...-8ad63622ef01', None, False, {}], None]`
// ⚠ 内层参数数组的顺序与元素类型都不可改：服务端按位置读 uuid / 保留字段 / 标志位。
inline MpValue BuildSyncUsingMod() {
    MpValue params = MpValue::make_array();
    params.push(MpValue::make_array());
    params.push(MpValue::make_str("c18e65aa-7b21-4637-9b63-8ad63622ef01"));
    params.push(MpValue::make_nil());
    params.push(MpValue::make_bool(false));
    params.push(MpValue::make_map());      // 空 dict -> 0x80

    MpValue inner = MpValue::make_array();
    inner.push(params);

    MpValue root = MpValue::make_array();
    root.push(MpValue::make_str("SyncUsingMod"));
    root.push(inner);
    root.push(MpValue::make_nil());
    return root;
}

} // namespace GameStartupLogic

namespace GameStartup {

// 真身 `_on_start_game` 的 C++ 等价物。
// 返回 true  = 已由 C++ 完整接管，调用方**不得**再把 `start_game` 派发给 Python
//              （否则 Python 侧 `_on_start_game` 会重复发 rpc、重复 load_all_plugins）。
// 返回 false = 本进程条件不满足（`--no-extra-callbacks`），应交回 Python 走完整流程。
bool HandleStartGame(ConnectInstance* session);

// spawn 收尾完成后启动插件（2.8.0 起插件的真正加载点）。
//
// 为什么不在 HandleStartGame 里加载：StartGame 只是「世界初始化开始」，
// 服务端这时还没把本客户端当成已进入世界 —— 之后还要等 PlayStatus(3 PlayerSpawn)
// 与 ChunkRadiusUpdated，客户端才回 ServerboundLoadingScreen(end) +
// SetLocalPlayerAsInitialised 完成收尾。在这个窗口里让插件发聊天/指令，
// 会被服务端判成「未就绪的客户端在发包」，本服直接 reason=90 bad_packet 断开。
//
// 幂等：同一进程只真正加载一次（内部 exchange 抢占）。
// 返回 true = 本次调用真正触发了加载；false = 之前已经加载过。
bool FinaliseSpawnPlugins();

// 兜底：在有界等待后强制加载插件。
//
// 收尾条件是 PlayStatus(3 PlayerSpawn) + ChunkRadiusUpdated **两件都到**，
// 部分服务端不下发其中之一，收尾就永不发生，插件也就永不加载 ——
// 表现为「连上了但所有插件命令都没反应」。这里超时后无条件加载。
//
// 调用点：HandleStartGame（起一个后台线程睡固定时长后检查）。
void SchedulePluginLoadFallback();

} // namespace GameStartup
