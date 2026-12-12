#pragma once
#include <vector>
#include "ConnectInstance.h"
#include "Logger.h"
// 见 Core/LoginAuth.h 同名注释：EasyUtils.h 的真身在 Crypto/，必须写显式路径。
#include "Crypto/EasyUtils.h"
#include "Base64Cpp.h"
#include "json/json.h"
#include "ECDSA.h"
#include "StartupParams.h"
#include "engine_wrapper.h"

class CallbackManager
{
public:
    // 形参用 const& 而非按值：包体只读，按值接收会让每个包多一次整包拷贝
    //（回调形参、各包类 Deserializ 形参均已去掉）。各包类内部的 BinaryReader
    // 统一用 borrow 借用构造，避免 new[] + memcpy 整包。
    static void onNetworkSetting(ConnectInstance*, const std::vector<uint8_t>&);
    static void onServerToClientHandshake(ConnectInstance*, const std::vector<uint8_t>&);
    static void onPlayStatus(ConnectInstance*, const std::vector<uint8_t>&);
    static void onResourcePacksInfo(ConnectInstance*, const std::vector<uint8_t>&);
    // 进服序列剩余三步（本轮补齐，见 docs/进服流程补齐报告.md）：
    //   onResourcePackStack          ID 7   资源包堆叠，只做事实透出（回包已在 onResourcePacksInfo 发过）
    //   onItemRegistry               ID 162 物品注册表；进服序列「世界开始加载」触发点，
    //                                        收到后必须发 ServerboundLoadingScreen(start)
    //   onSetLocalPlayerAsInitialised ID 113 入站同名包（我方是发送方，这里只做观察）
    static void onResourcePackStack(ConnectInstance*, const std::vector<uint8_t>&);
    static void onItemRegistry(ConnectInstance*, const std::vector<uint8_t>&);
    static void onSetLocalPlayerAsInitialised(ConnectInstance*, const std::vector<uint8_t>&);
    // 进服收尾：spawnStatusSeen 与 chunkRadiusSeen 都置位后，发一次
    // ServerboundLoadingScreen(end) + SetLocalPlayerAsInitialised{}。
    // 只在接收线程调用（非并发安全，靠 ConnectInstance::spawnFinalised 的 exchange 去重）。
    static void tryFinaliseSpawn(ConnectInstance*);
    static void onStartGame(ConnectInstance*, const std::vector<uint8_t>&);
    static void onPyRpc(ConnectInstance*, const std::vector<uint8_t>&);
    static void onDisconnect(ConnectInstance*, const std::vector<uint8_t>&);
    static void onText(ConnectInstance*, const std::vector<uint8_t>&);
    static void onAddPlayer(ConnectInstance*, const std::vector<uint8_t>&);
    static void onPlayerList(ConnectInstance*, const std::vector<uint8_t>&);
    static void onDeathInfo(ConnectInstance*, const std::vector<uint8_t>&);
    static void onIDCommandOutput(ConnectInstance*, const std::vector<uint8_t>&);
    static void onIDMovePlayer(ConnectInstance*, const std::vector<uint8_t>&);
    static void onIDMoveActorAbsolute(ConnectInstance*, const std::vector<uint8_t>&);
    static void onIDMoveActorDelta(ConnectInstance*, const std::vector<uint8_t>&);
    static void onIDCorrectPlayerMovePrediction(ConnectInstance*, const std::vector<uint8_t>&);

    static void onIDRespawn(ConnectInstance*, const std::vector<uint8_t>&);

    // ClientInstance::SocketInitialize 里无条件注册（此前只声明不挂）。
    //   onIDSetHealth             -> NeoSetLocalPlayerHealth（服务端血量唯一数据源）
    //   onIDUpdatePlayerGameType  -> 本地/他人的游戏模式（只有指向自己时改本地状态）
    // 解析在 Packets/ClientStatePackets.h（纯函数，对照实验 tools/client_state_parse_test.cpp）。
    static void onIDUpdatePlayerGameType(ConnectInstance*, const std::vector<uint8_t>&);
    static void onIDSetHealth(ConnectInstance*, const std::vector<uint8_t>&);

    // 数据源 = SetTime(10) 包的时间戳；算法与 prism `bot_conn.go:529-563` 的
    // handleSetTime 逐行对齐（Δ服务端刻 / Δ真实时间秒，clamp 20，首包仅建基线）。
    // 注册表里无条件挂上（见 ClientInstance::SocketInitialize）——它只读一个 int32
    // 并写一个 double，无副作用，不依赖任何开关。
    static void onIDSetTime(ConnectInstance*, const std::vector<uint8_t>&);

    static void onContainerOpen(ConnectInstance*, const std::vector<uint8_t>&);
    static void onContainerClose(ConnectInstance*, const std::vector<uint8_t>&);
    static void onInventoryContent(ConnectInstance*, const std::vector<uint8_t>&);
    // InventorySlot(50)：**单个槽位**变化。ContainerSetContent(49) 只在开窗时全量下发，
    // 清背包 / 拾取 / 其它玩家动容器都只走本包 —— 不接这条，窗口镜像永远停在进服那一刻。
    static void onInventorySlot(ConnectInstance*, const std::vector<uint8_t>&);
    // PlayerHotBar(48)：服务端回执当前选中槽。setHeldItem 等它确认切槽真正生效，
    // 未确认就发 /enchant 会打到上一件物品上（实测下界合金剑的附魔打到同箱的剑）。
    static void onPlayerHotBar(ConnectInstance*, const std::vector<uint8_t>&);
    // Event(65)：常加载 add/remove 的唯一回执通道（无 CommandOutput 回执）。
    static void onEvent(ConnectInstance*, const std::vector<uint8_t>&);
    // InventoryTransaction(30)：入站 normal 事务携带的 NewItem（捡起/丢弃/交换）。
    static void onInventoryTransaction(ConnectInstance*, const std::vector<uint8_t>&);
    // UpdateBlock(21)：单个方块变化。子区块缓存只在 SubChunk(58) 时整块刷新，
    // 进服之后才放下的箱子/铁砧只走本包 —— 不接这条，扫描会把新方块当成空气。
    static void onUpdateBlock(ConnectInstance*, const std::vector<uint8_t>&);
    // UpdateSubChunkBlocks(172)：子区块内批量方块变化，服务端发给**非放置者**。
    // 机器人看到的「别人刚放下的箱子/潜影盒」只走这条包，必须同步进子区块缓存。
    static void onUpdateSubChunkBlocks(ConnectInstance*, const std::vector<uint8_t>&);
    // ItemStackResponse(148)：交给 NeoLib 的事务等待方（DropItemFromHotBar / RenameItemWithAnvil）
    static void onItemStackResponse(ConnectInstance*, const std::vector<uint8_t>&);
    static void onBlockActorData(ConnectInstance*, const std::vector<uint8_t>&);
    static void onSubChunk(ConnectInstance*, const std::vector<uint8_t>&);
    // ClientCacheMissResponse(136)：服务端补发的子区块 blob（进服时的块数据全在这里）。
    // 不收就永远拿不到「进服之前就存在的方块」——SubChunkRequest 只会回 blob 哈希。
    static void onClientCacheMissResponse(ConnectInstance*, const std::vector<uint8_t>&);
    // StructureTemplateDataResponse(133)：结构请求（132）的回包。
    // 交给 StructureRequestManager 按 structure_name 一次性配对交付；
    // 无等待方的回包被丢弃（结构数据体积大，不做缓存）。
    static void onStructureTemplateDataResponse(ConnectInstance*, const std::vector<uint8_t>&);
    //   onLevelChunk(58) -> SubChunkClient::HandleLevelChunk（解析 blob 哈希，回 135）
    static void onLevelChunk(ConnectInstance*, const std::vector<uint8_t>&);
    static void runLoopAuthInput(ClientInstance*);

    //  原生状态填充回调（替代原 neomega-core DLL 的数据来源）
    // 把服务端状态写进 NeoLib 原生状态存储（NeoSetLocalPlayer* / NeoUpsertPlayer /
    // NeoUpsertEntity / NeoPush*），使 neolib / tooldelta / prism 的查询 API 可用。
    static void onUpdateAbilities(ConnectInstance*, const std::vector<uint8_t>&);
    static void onUpdateAttributes(ConnectInstance*, const std::vector<uint8_t>&);
    // SetActorData(39)：实体元数据（着火/潜行/疾跑/名称/空气值…）。
    // 落点 ActorDataStore（按 runtime_id 累计，因为本包是**增量**下发），
    // 对外查询走 NeoGetActorDataFlag / NeoGetActorDataNumber / NeoGetActorDataString。
    static void onSetActorData(ConnectInstance*, const std::vector<uint8_t>&);
    static void onSetPlayerGameType(ConnectInstance*, const std::vector<uint8_t>&);
    static void onAddActor(ConnectInstance*, const std::vector<uint8_t>&);
    static void onRemoveActor(ConnectInstance*, const std::vector<uint8_t>&);
    static void onChunkRadiusUpdated(ConnectInstance*, const std::vector<uint8_t>&);
    static void onChangeDimension(ConnectInstance*, const std::vector<uint8_t>&);
};