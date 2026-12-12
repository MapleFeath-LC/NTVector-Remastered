#pragma once
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

// neomega_windows_amd64.h 的 C API wrapper：char* / unsigned char* 由 malloc 分配，
// 用 FreeMem 释放。

/* -------- Go types for cgo -------- */
typedef signed char        GoInt8;
typedef unsigned char      GoUint8;
typedef short              GoInt16;
typedef unsigned short     GoUint16;
typedef int                GoInt32;
typedef unsigned int       GoUint32;
typedef long long          GoInt64;
typedef unsigned long long GoUint64;
typedef GoInt64            GoInt;
typedef GoUint64           GoUint;
typedef size_t             GoUintptr;
typedef float              GoFloat32;
typedef double             GoFloat64;

/* -------- neomega types -------- */

// 游戏事件统一由 engine（PythonEventEngine::trigger）推送。

struct JsonStrAsIsGamePacketBytes_return {
    char*  r0;
    GoInt  r1;
    char*  r2;
};
typedef struct JsonStrAsIsGamePacketBytes_return NEOJsonAsPacketBytesReturn; /* alias */

// 字节负载返回结构。TranslateChunkNBT 的 restype 是 {CBytes; CInt}（16 字节）。
struct NEOBytesReturn {
    void*   bs;
    int32_t length;
};
typedef struct NEOBytesReturn NEOTranslateChunkNBTReturn;

/* ---- 生命周期 ----
 * 第 83 轮：移除 OmegaAvailable / ConnectOmega / StartOmega / ResetGOmega。
 * Vector 自带游戏连接与包解析，本进程即为接入点，不存在需拉起的外部 neomega 进程，
 * 这 4 个函数自始只是「置标志 / 返回 NULL」的空壳。
 * 保留 OmegaAPIVersion：它是能力位声明（>=115 才允许 SetPacketFilterMode），
 * 与「是否连接」无关，ToolDelta 侧据此选择消费路径。 */
int32_t OmegaAPIVersion(void);          /* 必须 >= 115 才能开 SetPacketFilterMode */

/* ---- 事件队列 ----
 * 第 84 轮：EventPoll / OmitEvent / ConsumePlayerChange / ConsumeSoftData /
 * ConsumeSoftCall 全部删除（拉式事件队列下线），事件统一由 engine 推送。 */

/* Command response consumer (used by prism.wait_cmd etc.) */
char* ConsumeCommandResponseCB(void);
/* 阻塞等待命令响应到达（最多 timeout_ms 毫秒）；响应到达即刻返回。
   返回后仍需调用 ConsumeCommandResponseCB() 取走响应。 */
void  NeoWaitCommandResponse(int timeout_ms);

/* ---- 按 guid 取命令响应（engine.command_wait / command_exec 用）----
 * 与上面的全局队列并存：发送前 NeoWatchCommandGuid 登记，响应到达时按 guid 分流；
 * 没有登记时整个分流路径被原子标志短路，常规命令输出不承担额外锁开销。 */
void  NeoWatchCommandGuid(const char* guid);      /* 登记：等待该 guid 的 CommandOutput */
void  NeoUnwatchCommandGuid(const char* guid);    /* 取消登记并丢弃已到达的响应 */
char* NeoTakeCommandResponseByGuid(const char* guid);  /* 取走响应（调用方 FreeMem） */
void  NeoWaitCommandResponseByGuid(const char* guid, int timeout_ms);
int   NeoCommandGuidWatchCount(void);             /* 仍在等输出的命令数 */
char* ConsumeChat(void); /* used by prism.wait_msg */
/* 阻塞等待聊天消息到达（最多 timeout_ms 毫秒）；到达即刻返回。
   返回后仍需调用 ConsumeChat() 取走消息。 */
void  NeoWaitChat(int timeout_ms);

/* ---- 聊天等待者（ToolDelta waitMsg / ConsumeChat 语义） ----
 * 与上面的 g_chatQueue 拉取式队列不同：按玩家等待者直接投递单条消息，不依赖监听开关。
 * 同一玩家只保留一个等待者，新等待者会作废旧等待者（旧 waitMsg 立即返回 NULL），
 * 菜单退出后不会残留消费方。 */
/* 把一条聊天投递给最早的匹配等待者（先精确玩家、后任意玩家）。
 * 返回 true 表示消息已被某个 waitMsg 取走，调用方应跳过插件聊天监听回调。 */
bool  NeoOfferChatToWaiter(const char* player, const char* msg);
/* 注册等待者并阻塞到消息到达 / 超时 / 被同玩家的新等待者作废。
 * 返回 strdup_alloc 的消息副本（调用方 FreeMem），无消息返回 nullptr。
 * 调用方须在已释放 GIL 的状态下调用（内部会阻塞）。 */
char* NeoWaitPlayerChat(const char* player, int timeout_ms);

/* ============================================================
 *  Command: send commands to the game
 *  ============================================================ */

void SendWebSocketCommandNeedResponse(char* cmd, char* retrieverID);
void SendPlayerCommandNeedResponse   (char* cmd, char* retrieverID);
void SendWebSocketCommandOmitResponse(char* cmd);
void SendPlayerCommandOmitResponse   (char* cmd);
void SendWOCommand                   (char* cmd);

// 及其 JSON / Bytes 包装）整体下线 —— 生产端全库零调用点，且原本经拉式事件队列投递。

/* ============================================================
 *  Packets: send / receive / filter
 *  ============================================================ */

/* SendGamePacket(packetID, jsonStr) -> err =?*/
char* SendGamePacket(GoInt packetID, char* jsonStr);

/* neo_conn.py Vectorbuild -> neomega bridge */
char* SendJsonGamePacket   (int32_t packetID, const char* json_bytes, int32_t json_len);
char* SendMsgpackGamePacket(int32_t packetID, const char* mp_bytes,   int32_t mp_len);
char* SendCustomGamePacket (int32_t packetID, const char* data,       int32_t len);
char* SendBytesGamePacket  (int32_t packetID, const char* data,       int32_t len);

/* JsonStrAsIsGamePacketBytes: pack JSON into Bedrock binary frame */
struct JsonStrAsIsGamePacketBytes_return JsonStrAsIsGamePacketBytes(GoInt packetID, char* jsonStr);

/* Packet listen status helpers（第 84 轮：全包监听改经 on_any_packet 事件投递） */
void  ListenAllPackets(void);
void  ResetListenPacketsStatus(void);
char* GetPacketNameIDMapping(void);

/* ============================================================
 *  Bot & player info query
 *  ============================================================ */

char* GetClientMaintainedBotBasicInfo(void);
char* GetClientMaintainedExtendInfo(void);
void  AddGPlayerUsingCount(char* uuid, GoInt delta);
void  ForceReleaseBindPlayer(char* uuidStr);
char* GetAllOnlinePlayers(void);
/* 批量导出在线玩家坐标（原 前置_循环获取玩家坐标 的 /querytarget @a 替代）。
 * 数据源：玩家表(online) × 实体表(坐标/朝向)；机器人自身不在实体表，回落 g_local。
 * 尚未收到实体位置的玩家直接跳过（与插件「拿不到就不发布」一致）。
 * 返回 JSON 对象：{ "<name>": {"x":..,"y":..,"z":..,"yRot":..,"dimension":..}, ... }
 * dimension 统一取本地玩家当前维度 —— AddPlayer/MovePlayer 包不含维度字段。 */
char* GetAllPlayersPos(void);
char* GetPlayerByName(char* name);
char* GetPlayerByUUID(char* uuid);

/* 断线/换服时清空玩家与实体登记表（会话级视图：不保留上一个服务器的数据，
   也避免没收到 RemoveActor 的实体跨会话无限滞留）。 */
void  NeoClearPlayerAndEntityState(void);

/* ============================================================
 *  Player queries by uuidStr
 *  ============================================================ */

char*    PlayerName                (char* uuidStr);
GoInt64  PlayerEntityUniqueID      (char* uuidStr);
GoInt64  PlayerLoginTime           (char* uuidStr);
char*    PlayerPlatformChatID      (char* uuidStr);
GoInt32  PlayerBuildPlatform       (char* uuidStr);
char*    PlayerSkinID              (char* uuidStr);
GoUint8  PlayerCanBuild            (char* uuidStr);
void     PlayerSetBuild            (char* uuidStr, GoUint8 allow);
GoUint8  PlayerCanMine             (char* uuidStr);
void     PlayerSetMine             (char* uuidStr, GoUint8 allow);
GoUint8  PlayerCanDoorsAndSwitches (char* uuidStr);
void     PlayerSetDoorsAndSwitches (char* uuidStr, GoUint8 allow);
GoUint8  PlayerCanOpenContainers   (char* uuidStr);
void     PlayerSetOpenContainers   (char* uuidStr, GoUint8 allow);
GoUint8  PlayerCanAttackPlayers    (char* uuidStr);
void     PlayerSetAttackPlayers    (char* uuidStr, GoUint8 allow);
GoUint8  PlayerCanAttackMobs       (char* uuidStr);
void     PlayerSetAttackMobs       (char* uuidStr, GoUint8 allow);
GoUint8  PlayerCanOperatorCommands (char* uuidStr);
void     PlayerSetOperatorCommands (char* uuidStr, GoUint8 allow);
GoUint8  PlayerCanTeleport         (char* uuidStr);
void     PlayerSetTeleport         (char* uuidStr, GoUint8 allow);
GoUint8  PlayerStatusInvulnerable  (char* uuidStr);
GoUint8  PlayerStatusFlying        (char* uuidStr);
GoUint8  PlayerStatusMayFly        (char* uuidStr);
char*    PlayerDeviceID            (char* uuidStr);
GoUint64 PlayerEntityRuntimeID     (char* uuidStr);
GoUint8  PlayerIsOP                (char* uuidStr);
GoUint8  PlayerOnline              (char* uuidStr);
void     PlayerChat                (char* uuidStr, char* msg);
void     PlayerTitle               (char* uuidStr, char* title, char* subTitle);
void     PlayerActionBar           (char* uuidStr, char* actionBar);

/* ============================================================
 *  Bot actions / block operations / listening
 *  ============================================================ */

char*   UseHotbarItem          (GoUint8 slotID);
char*   RenameItemWithAnvil    (GoInt anvilPosX, GoInt anvilPosY, GoInt anvilPosZ,
                                GoUint32 blockNEMCRID, GoUint8 hotbarSlot, char* newName);
// 同上，但 drop_item == 0 时**保留物品在快捷栏里**、不执行上游那句 DropItemFromHotBar。
// 导入侧需要改好名之后立刻把物品放进容器，物品掉在地上反而要多一步捡回来
//（而且掉落物有时间窗、可能被别的实体吸走）。
char*   RenameItemWithAnvilEx  (GoInt anvilPosX, GoInt anvilPosY, GoInt anvilPosZ,
                                GoUint32 blockNEMCRID, GoUint8 hotbarSlot, char* newName,
                                GoUint8 dropItem);
// 同上，额外接受「插件已知的该格 stack id / 数量」。
// 铁砧阶段开始前插件做过 /tp，本地 window 0 镜像会被整片重置成空气，而铁砧的
// ContainerOpen 只补回被请求的那一格 —— 一批多件时第 2 件起就查不到 stack id。
// 插件那边每件在 /enchant 之后都拿到了服务端认可的 stack id，直接传下来即可，
// 完全不必读镜像。expected 传 0 时行为与 RenameItemWithAnvilEx 完全一致。
char*   RenameItemWithAnvilEx2 (GoInt anvilPosX, GoInt anvilPosY, GoInt anvilPosZ,
                                GoUint32 blockNEMCRID, GoUint8 hotbarSlot, char* newName,
                                GoUint8 dropItem, GoInt32 expectedStackId,
                                GoUint8 expectedCount);
GoInt32 GetBlockRuntimeID      (char* blockID);
void    DropItemFromHotBar     (GoUint8 hotbarSlot);
void    PlaceCommandBlock      (char* option);
void    ListenChat             (void);
void    FreeMem                (void* address);

// Vectorbuild 扩展：neomega C API 之外的额外 helper（游戏设置读取、blob 缓存、
// 区块 NBT / MC 字节转换、玩家/实体位置与血量查询等）。

/* --- 结构请求（M47）---
 * 上游 neomega 的 C API **没有**导出这套能力（AreaRequester 只在 Go 侧内部使用），
 * 故这是 Vectorbuild 扩展。协议依据：
 *   StructureTemplateDataRequest(132) / Response(133) —— 注意 132 的包头是 varint，
 *   132 > 127 必须按 2 字节编码（见 Packets/StructureTemplateDataRequest.cpp）。
 *
 * 这是 Bedrock 协议里**唯一**能读到方块实体 NBT（命令块 Command 字段、容器内容、
 * 告示牌文字）的路径 —— 没有独立的「读方块 NBT」包。
 *
 * 两个函数都**阻塞**直到收到 133 或超时；返回 JSON 字符串，调用方用 FreeMem 释放。
 * 失败也返回 JSON（形如 {"success":false,"error":"..."}），只有内存分配失败才返回
 * nullptr —— 这样调用方永远只需检查一次「是不是 nullptr」再解析 success。 */

/* 请求一块区域的结构快照。
 *   x/y/z        区域**最小角**的世界坐标
 *   size_x/y/z   三轴尺寸，必须都 > 0
 *   structure_name 可为 nullptr / 空串 ⇒ 自动生成唯一名（推荐）
 *   timeout_ms   等待 133 的超时；<=0 ⇒ 用默认 3000
 * 成功时 JSON：
 *   { "success":true, "structure_name":"...", "format_version":N,
 *     "origin":[x,y,z], "size":[sx,sy,sz],
 *     "palette":[{"name":"minecraft:xxx","states":{...}}, ...],
 *     "foreground":[调色板下标...], "background":[...],
 *     "blocks":[{"x":..,"y":..,"z":..,"name":"minecraft:xxx","nbt":{...}}, ...] }
 * foreground/background 用 -1 表示空气；blocks 只含带 block_entity_data 的位置。 */
char* RequestStructure(int64_t x, int64_t y, int64_t z,
                       int32_t size_x, int32_t size_y, int32_t size_z,
                       const char* structure_name, int32_t timeout_ms);

/* 读单个方块的方块实体 NBT（等价于上面的 1x1x1 请求）。
 * 成功时 JSON：{ "success":true, "found":bool, "nbt":{...} }
 *   found=false 表示该位置没有方块实体数据（不是错误）。 */
char* GetBlockEntityNBT(int64_t x, int64_t y, int64_t z, int32_t timeout_ms);

/* 在飞的结构请求数（排障用；正常恒为 0）。 */
int64_t NeoStructureRequestPendingCount(void);

/* ============================================================
 *  M48：方块 NBT 写入器（FFM `nbt_assigner` 的对等物）
 *
 *  「主动构造并写入任意方块 NBT」的能力。协议里**没有**「写方块 NBT」的包，
 *  可行路径只有这几条（全部由本组 API 覆盖）：
 *    · BlockActorData(56)                  —— 通用主路径（告示牌文本、容器名、展示框物品…）
 *    · CommandBlockUpdate(78)              —— 命令方块专用
 *    · StructureBlockUpdate(90)            —— 结构方块专用
 *    · LecternUpdate(125)                  —— 讲台页码
 *    · PlayerToggleCrafterSlotRequest(306) —— 合成器禁用槽位
 *    · `replaceitem block ... slot.container` —— 容器内容
 *    · `setblock`                          —— 放置本体
 *  写入后可用 M47 的 132/133 回读校验（见 NeoPlaceNbtBlock 的 verify 参数）。
 *
 *  ⚠ 与 FFM 的差异：FFM 的十类方块多数靠**真实玩家操作工序**合成（染料点击、铁砧改名、
 *    织布机染色、PickBlock、寻路靠近）。本工程是协议客户端、无实体玩家，故只做
 *    「协议 / 命令可达」的那条路 —— 这是本组 API 的边界，不是遗漏。
 * ============================================================ */

/* 查某个方块的方块实体 schema（方块名 -> 类别 / 实体 id / 标量字段表）。
 * 成功时 JSON：{ "success":true, "block_name":"...", "supported":bool, "kind":"container",
 *                "entity_id":"Chest", "scalar_fields":[{"name":"Findable","type":"byte"}, ...] }
 * 用途：调用方在构造 NBT 前自检「这个字段该用哪种类型」，避免 Byte/Int 写混导致整包被拒。 */
char* NeoBlockNbtSchema(const char* block_name);

/* 写方块实体 NBT（BlockActorData(56)，客户端 -> 服务端）。
 *   block_name 可为 nullptr：此时走**通用推断**（number 一律 Int/Double，不注入 id）；
 *              给了方块名则按 schema 定型并自动补 id。
 *   nbt_json   方块实体 NBT 的 JSON 对象；需要精确类型时用 {"__t":"short","v":255} 标注。
 * 成功时 JSON：{ "success":true, "position":[x,y,z], "bytes":N }
 * ⚠ NBT 编码失败（超深/超长）返回 success=false —— 不会「发了空包还报成功」。 */
char* NeoWriteBlockActorNbt(int64_t x, int64_t y, int64_t z,
                            const char* block_name, const char* nbt_json);

/* 一次写完一整块告示牌（正反各四行 + 颜色 + 发光 + 上蜡 + 老式字段）。
 *   front / back  "第一行\n第二行" 或 JSON 数组串 '["一","二"]'，按 4 行截断。
 *   color_argb    0xAARRGGBB；-1 = 不透明黑（0xFF000000，Bedrock 默认）。
 *   glowing/waxed/legacy/hanging  0 或 1。
 * 成功时 JSON：{ "success":true, "entity_id":"Sign"|"HangingSign",
 *                "position":[x,y,z], "bytes":N, "lines":N }
 * 用途：告示牌是本工程里最容易「写成功但游戏里是空白牌」的方块 —— 行要不要用 '\n'
 *       连、FrontText 该用哪几个子字段、悬挂牌要换实体 id，都在这里一次收口。 */
char* NeoWriteSignText(int64_t x, int64_t y, int64_t z,
                       const char* front, const char* back,
                       int32_t color_argb, int32_t glowing, int32_t waxed,
                       int32_t legacy, int32_t hanging);

/* 批量写方块实体 NBT（一次调用写完整片牌子/箱子，省掉逐条跨语言往返）。
 *   batch_json    [ {"x":0,"y":64,"z":0,"block":"minecraft:oak_sign","nbt":{...}}, ... ]
 *                 block 可省（省了走通用推断，不注入 id）。
 *   stop_on_error 1 = 第一条失败即停；0 = 尽量写完并逐条报告。
 *   delay_ms      每条之间的间隔（同一 tick 内大量 BlockActorData 会被服务端丢弃，
 *                 实测 0 会掉牌，建议 8~20）。
 * 成功时 JSON：{ "success":bool, "sent":N, "failed":N, "total":N,
 *                "results":[{"index":i,"ok":bool,"bytes":N|"error":"..."}] } */
char* NeoWriteBlockActorNbtBatch(const char* batch_json, int32_t stop_on_error, int32_t delay_ms);

/* 更新结构方块（StructureBlockUpdate(90)）。nbt_json 的键名与结构方块 NBT 一致
 * （structureName / dataField / data / ignoreEntities / removeBlocks / rotation / mirror /
 *   animationMode / animationSeconds / integrity / seed / xStructureSize 等）。 */
char* NeoUpdateStructureBlock(int64_t x, int64_t y, int64_t z, const char* nbt_json);

/* 更新讲台页码（LecternUpdate(125)）。page/page_count 会被夹到 0..255。 */
char* NeoUpdateLectern(int64_t x, int64_t y, int64_t z, int32_t page, int32_t page_count);

/* 切换合成器某个槽位的禁用状态（PlayerToggleCrafterSlotRequest(306)）。slot 必须 0..8。 */
char* NeoToggleCrafterSlot(int64_t x, int64_t y, int64_t z, int32_t slot, int32_t disabled);

/* 写容器内容（`replaceitem block <pos> slot.container <n> <name> <count> <damage>`）。
 * items_json 形如 [{"slot":0,"name":"minecraft:stone","count":1,"damage":0}, ...]
 * （也接受 NBT 风格的 Slot/Name/Count/Damage 键名）。
 * 成功时 JSON：{ "success":true, "sent":N } */
char* NeoWriteContainerItems(int64_t x, int64_t y, int64_t z, const char* items_json);

/* 一站式：setblock 放方块 -> 按类别选包写 NBT -> 可选回读校验。
 *   block_states 可为 nullptr（不带方块状态）。
 *   nbt_json     可为 nullptr（只放方块、不写 NBT）。
 *   verify != 0  时用 M47 的 132/133 读回 1x1x1 并逐字段比对（timeout_ms 为读回超时）。
 * 成功时 JSON：{ "success":true, "verified":bool, "mismatches":[...], "readback":{...} }
 * 失败（不支持该方块 / 回读不符）时 success=false 并给出 error 或 mismatches。 */
char* NeoPlaceNbtBlock(int64_t x, int64_t y, int64_t z,
                       const char* block_name, const char* block_states,
                       const char* nbt_json, int32_t verify, int32_t timeout_ms);


/* --- Command / settings accessors --- */
void SendSettingsCommand(const char* cmd);
void SendPyRpcCommand   (const char* json_data);

/* --- Packet filter toggle --- */
char* SetPacketFilterMode(int32_t pkID, uint8_t enabled);

/* --- Chunk NBT 转换 --- */
NEOTranslateChunkNBTReturn TranslateChunkNBT(const uint8_t* nbt, int32_t nbt_len);

/* --- Player query helpers --- */
char*   PlayerUUID(const char* uuidStr);
char*   PlayerXUID(const char* uuidStr);
int32_t GetBlockRuntimeIDByLegacy(int32_t legacy_id);

/* --- Game state / position / entity --- */
char*    GetGameSetting           (const char* key);
char*    GetSettingFromServer     (const char* key);
int32_t  GetClientVersion         (void);
int32_t  GetClientRuntimeID       (void);
char*    GetClientEntityUniqueID  (void);
int32_t  GetClientGameMode        (void);
int32_t  GetClientIsFlying        (void);
// 本地玩家 OP：-1 = 尚未收到 UpdateAbilities(187)（未知）/ 0 = 没有 / 1 = 有。
int32_t  GetClientIsOp            (void);
int32_t  GetClientDimension       (void);
int32_t  GetBlockRuntimeIDByName  (const char* block_name);
// (name, states) -> hash：states 按结构化 JSON 比较（忽略空白/键序）。
// 插件从 get_subchunk_blocks 拿到的 name/states 即注册表原始值，用它可在零网络往返下
// 精确复原被点方块的 runtime id（比按坐标查询更可靠）。states 为空/null 时按名字取第一条。
int32_t  GetBlockRuntimeIDByNameAndStates(const char* block_name, const char* states_json);
int32_t  GetBlockRuntimeIDByBlockPos(int64_t x, int64_t y, int64_t z);
// 与上面两个同义，但用 bool + uint32 输出「找到的 hash」：方块 hash 是 32 位无符号，
// 约一半的合法值最高位为 1（如 minecraft:chest north = 0xbc85430e），转 int32 后为负，
// 用 -1 作失败哨兵的接口会把它们误判成「找不到」。发包路径必须用这两个。
bool     TryGetBlockRuntimeIDByNameAndStates(const char* block_name, const char* states_json,
                                             uint32_t& out);
bool     TryGetBlockRuntimeIDByBlockPos(int64_t x, int64_t y, int64_t z, uint32_t& out);
char*    GetBlockPosition         (int32_t runtime_id);
char*    GetPlayerPos             (void);
char*    GetPlayerRot             (void);
double   GetPlayerYaw             (void);
double   GetPlayerPitch           (void);
int32_t  GetPlayerOnGround        (void);
int32_t  GetPlayerIsCreative      (void);
int32_t  GetPlayerIsSneaking      (void);
int32_t  GetPlayerIsSprinting     (void);
double   GetPlayerHealth          (void);
int32_t  GetPlayerAir             (void);

/* --- Entity queries --- */
char*    GetEntityPos             (int64_t entity_unique_id);
char*    GetEntityRot             (int64_t entity_unique_id);
double   GetEntityHP              (int64_t entity_unique_id);
int32_t  GetEntityLif             (int64_t entity_unique_id);
char*    GetEntityUniqueID        (int32_t runtime_id);
int32_t  GetEntityRuntimeIDByUUID (const char* entity_unique_id);

/* --- C++ helper for Python: signal command response completion --- */
void neo_complete_command_output(const char* retrieverID, const char* cmd_output_json);

// Vector 原生状态写入 API（取代原 neomega-core DLL，全部数据由本进程内的包解析填充）。
// 契约：字符串参数为 UTF-8，函数内部自行拷贝；全部线程安全（内部单一互斥量 g_neoMutex）；
// 只写状态，不触发 Python 事件。

/* --- 本地玩家 --- */
void NeoSetLocalPlayerIds     (int64_t entity_runtime_id, int64_t entity_unique_id);
// 机器人名字（neomega BotName）：进服前先写入启动器的 DisplayName 占位，
// PlayerList 到达后用服务端下发的本地玩家名校正。
void NeoSetLocalPlayerName    (const char* name);
// 本地玩家名字只读快照（UTF-8，调用方 FreeMem）。未进服/名字未知时返回 nullptr。
// bot_name/get_robotname 与「按名字判断是不是机器人自己」走这里，避免每次
// 都拼一份完整的基础信息 JSON。
char* NeoGetLocalPlayerName   (void);
// 本地玩家 unique id 只读访问（C++ 内部用，供 UpdatePlayerGameType(151) 判断「改的是不是我」）。
// neomega 的 Python 契约里没有这一项，故**不**进 Stubs/*.pyi，也不做 pybind 绑定。
// 身份尚未建立（StartGame/AddPlayer 之前）时返回 0。
int64_t NeoGetLocalPlayerUniqueId(void);
void NeoSetLocalPlayerPos     (double x, double y, double z, int32_t dimension);
void NeoSetLocalPlayerRot     (double yaw, double pitch, double head_yaw);
/* --- 合并写入（性能）：MovePlayer / CorrectPlayerMovePrediction 专用 ---
 * 一次加锁完成 on_ground + ids + pos + rot 的全部写入，语义与逐个调用上述
 * setter **逐字段等价**（含「非 0 才写」「dimension >= 0 才写」的守卫）。
 * 动机：MovePlayer 每 tick 一条，逐个调用会在接收线程上产生 4 次串行加锁。
 * dimension 传 -1 = 不改维度。 */
void NeoSetLocalPlayerOnMove  (uint8_t on_ground,
                               int64_t entity_runtime_id, int64_t entity_unique_id,
                               double x, double y, double z, int32_t dimension,
                               double yaw, double pitch, double head_yaw);
void NeoSetLocalPlayerHealth  (double health, int32_t air);
void NeoSetLocalPlayerGameMode(int32_t game_mode);
void NeoSetLocalPlayerClientVersion(int32_t version);
/* flags: bit0 on_ground, bit1 flying, bit2 sneaking, bit3 sprinting,
 *        bit4 creative, bit5 invulnerable, bit6 may_fly */
void NeoSetLocalPlayerFlags   (uint32_t flags);

/* --- 第 60 轮：把**已解析出的**原生状态补写进本地玩家 flags ---
 * 背景（审计结论，不是猜测）：flags 的六个位此前**没有任何写入点** —— 唯一整字写入口
 * NeoSetLocalPlayerFlags() 零调用点，于是 GetPlayerOnGround() / GetClientIsFlying() /
 * GetPlayerIsSneaking() / GetPlayerIsSprinting() 全部恒定返回 0，
 * GetClientMaintainedExtendInfo() 的 BotOnGround / BotFlying 亦然。
 * 下面两个入口只做「搬运」，不引入新的数据来源，因此不会产生新的错误值：
 *   NeoSetLocalPlayerOnGround      <- LocalPlayer::onGround（服务端下发，第 59 轮）
 *   NeoSetLocalPlayerAbilityFlags  <- UpdateAbilities(187) 的 AbilityLayer::Abilities
 * ⚠ LF_SNEAKING / LF_SPRINTING 仍无原生数据源（服务端不下发 PlayerAction 给客户端，
 *   本工程也未注册 PlayerAction 回调），**刻意不猜**，保持 0。 */
void NeoSetLocalPlayerOnGround     (uint8_t on_ground);
void NeoSetLocalPlayerAbilityFlags (int64_t entity_unique_id, uint32_t abilities);
/* --- 本地玩家 OP 位 ---
 * 数据源 = UpdateAbilities(187) 的 CommandPermissions（>0 即 OP）。与 abilities 里的
 * AB_OPERATOR 位分开记：网易服务端常见「只给命令权限、不给 operator 能力位」。
 * entity_unique_id 不是本地玩家时内部直接忽略，调用方无需自己判。 */
void NeoSetLocalPlayerOperator    (int64_t entity_unique_id, uint8_t is_op);

/* --- 服务端实时 TPS（高精度多口径） ---
 * 数据源 = 服务端 SetTime(10) 包的时间戳。每收到一个包，由
 * CallbackManager::onIDSetTime 调 NeoPushServerTickSample 推入一个样本，
 * 内部用 steady_clock 记录到达时刻并维护 1 秒滑动窗口。
 *
 * 四个口径（见 NeoGetServerTpsReport）：
 *   instant —— 相邻两包的 Δ服务端刻 / Δ真实秒（单间隔，抖动大，反映最新瞬间）
 *   window  —— 1 秒滑动窗口整体相除（高精度主值，抗网络抖动）
 *   ewma    —— window 的指数加权平均（alpha=1/8，最稳）
 *   min/max —— 窗口内 instant 的极值（抖动区间）
 * 全部 clamp 到 40（= MSPT 下限 25ms，防计时毛刺；正常 Bedrock 服务端 0~40）。
 *
 * 设计依据：单间隔瞬时值把网络抖动直接当成 TPS 抖动；窗口越长越平滑、响应越慢，
 * 窗口取 1 秒（约 5~20 个样本）兼顾两者。钳位取 40 而非 20：1 秒窗口已消除同毫秒
 * 多包的超采样噪声，钳到理论峰值 20 会把「服务端跑得比 20 TPS 更快（MSPT<50ms）」
 * 的真实富余信号抹掉。 */

/* 长窗口平均（第 101 轮）：1 / 5 / 10 分钟。
 *
 * 口径与 window 同法，只是跨度更长：窗口平均 TPS = Δ服务端刻 / Δ真实秒，
 * 锚点取「最后一个不晚于 now - span 的样本」。
 *
 * MSPT 平均 = 1000 / 该窗口平均 TPS —— 这不是近似换算，而是恒等：
 *   平均 MSPT = 窗口内总毫秒 / 总刻数 = (Δ秒 × 1000) / Δ刻
 *             = 1000 / (Δ刻 / Δ秒) = 1000 / 平均 TPS。
 * 故两个值始终自洽（不会出现「平均 TPS 高但平均 MSPT 也高」的矛盾组合）。 */
struct NeoTpsWindowAvg {
    bool   ready;   // 采样跨度是否已覆盖整个窗口（false ⇒ 数值无意义，勿读）
    double tps;     // 窗口平均 TPS（未就绪 = 0）
    double mspt;    // 窗口平均 MSPT = 1000 / tps（未就绪 = -1）
};

struct NeoServerTpsReport {
    bool   ready;       // 是否已算出有效窗口值
    double instant;     // 最近单间隔 TPS（未算出=0）
    double window;      // 1s 滑动窗口 TPS（未算出=0）
    double ewma;        // window 的 EWMA（未算出=0）
    double min;         // 窗口内 instant 最小（未算出=0）
    double max;         // 窗口内 instant 最大（未算出=0）
    NeoTpsWindowAvg avg_1m;
    NeoTpsWindowAvg avg_5m;
    NeoTpsWindowAvg avg_10m;
};
void NeoPushServerTickSample(int32_t server_tick);
void NeoGetServerTpsReport(NeoServerTpsReport& out);

/* 便捷读取：高精度主值 = 1s 窗口 TPS；从未收到 SetTime / 窗口未重建时为 0.0。
 * 语义与旧版 NeoGetServerTps 一致（未就绪=0），只是值更平滑。 */
double NeoGetServerTps(void);

/* --- 服务端 MSPT（毫秒每刻） = 1000 / 窗口TPS ---
 * 语义：服务端**每游戏刻**平均花费的真实毫秒数。TPS=20 时 = 50ms（理论基准）。
 * ⚠ TPS 钳位上限 40，故 MSPT **下限**是 25ms：「服务端跑得比 40 TPS 更快」测不出来。
 *   判断掉刻看 MSPT 是否 > 50；MSPT < 50 表示服务端有富余（跑得比基准 20 TPS 更快）。
 *   窗口 TPS 未算出时返回 -1.0（不返回 0，0 会被误读成「每刻 0ms、跑得飞快」）。 */
double NeoGetServerMspt(void);

/* --- 玩家表（PlayerList 包） --- */
void NeoUpsertPlayer(const char* name, const char* uuid, const char* xuid,
                     const char* platform_chat_id, const char* skin_id,
                     int64_t entity_unique_id, int32_t build_platform,
                     uint8_t is_op, uint8_t host, uint8_t sub_client);
void NeoRemovePlayer       (const char* uuid);
void NeoSetPlayerOnline    (const char* uuid, uint8_t online);
/* 设备 ID 来自 AddPlayer(12) 包尾的网易扩展字段（见 Packets/AddPlayerTail.h）。
   单独 setter：该包与 PlayerList(63) 到达顺序不固定，不宜并入 NeoUpsertPlayer。 */
void NeoSetPlayerDeviceID  (const char* uuid, const char* device_id);
void NeoSetPlayerAbilities (const char* uuid, uint32_t abilities,
                            uint32_t player_permissions, uint32_t command_permissions);
/* 按实体唯一 ID 设置能力（UpdateAbilities(187) 只给 entity_unique_id） */
void NeoSetPlayerAbilitiesByEntity(int64_t entity_unique_id, uint32_t abilities,
                                   uint32_t player_permissions, uint32_t command_permissions);
/* --- 玩家存活状态（PyRpc / ModEventS2C / OnPlayerDie；原 前置_玩家死亡检测 的 C++ 下沉）---
 * died != 0 表示死亡，0 表示重生。按实体唯一 ID 定位玩家，同时维护实体表 alive 位。
 * 返回值：玩家名（malloc 副本，调用方 free）；定位不到玩家时返回 nullptr。
 * 收包线程（CallbackManager::onPyRpc）直接调用，无需插件自行解 msgpack。 */
char*   NeoApplyPlayerDie      (int64_t entity_unique_id, uint8_t died);
/* 存活状态：1 = 存活 / 0 = 死亡 / -1 = 未知（未登记该实体） */
int32_t NeoGetPlayerAliveState (int64_t entity_unique_id);

/* --- 实体表（AddPlayer / MovePlayer / UpdateAttributes / RemoveActor） --- */
void NeoUpsertEntity (int64_t entity_unique_id, int64_t runtime_id, const char* type,
                      double x, double y, double z, double yaw, double pitch);
/* spawn 场景专用：实体不存在则建表，已存在则**保留其坐标/朝向**（不像
 * NeoUpsertEntity 那样无条件覆盖）。用于「调用方已写过真实坐标，此处只想
 * 补 runtime_id 映射 + 通知」的场合（onAddPlayer / onAddActor / entity_spawn）。 */
void NeoEnsureEntity (int64_t entity_unique_id, int64_t runtime_id, const char* type);
void NeoSetEntityPos (int64_t entity_unique_id, double x, double y, double z,
                      double yaw, double pitch);
/* 按 runtime_id 定位实体（MoveActor* / MovePlayer 只给 runtime_id）。
 * 若该 runtime_id 尚未与任何 unique_id 建立关联，则忽略。 */
void NeoSetEntityPosByRuntimeId(int64_t runtime_id, double x, double y, double z,
                                double yaw, double pitch);
void NeoSetEntityHealth(int64_t entity_unique_id, double hp);
void NeoRemoveEntity (int64_t entity_unique_id);

/* --- 实体元数据（SetActorData(39) -> ActorDataStore） ---
 * 数据源：CallbackManager::onSetActorData 按 runtime_id 累计（本包是**增量**下发）。
 * 查询口径与 neomega EntityMetadata.Flag 一致：键不存在 / 该位为 0 都返回 0。
 * key 取 EntityDataKey*，bit 取 EntityDataFlag*（见 Packets/EntityMetadata.h）。
 * NeoGetActorDataString 返回 malloc 出来的副本（无记录或非字符串键返回 NULL），
 * 与 NeoBlockNbtSchema 等既有 char* API 同约定 —— 调用方负责 free。 */
int    NeoHasActorData      (int64_t runtime_id);
int    NeoGetActorDataFlag  (int64_t runtime_id, uint32_t key, uint32_t bit);
double NeoGetActorDataNumber(int64_t runtime_id, uint32_t key);
char*  NeoGetActorDataString(int64_t runtime_id, uint32_t key);

/* --- 事件投递（写入 prism 的查询队列） ---
 *  由 CallbackManager 在收到游戏数据时调用。engine 事件（on_text / on_player_list /
 *  on_command_output）另由 CallbackManager 内部 trigger。 */
void NeoPushChat         (const char* player, const char* msg);
/* 带文本类型的投递：textType 取 packet_text 的 type（1=chat，7=whisper）。
 *  第 84 轮：whisper 的命令方块订阅 / 输入拦截分流已随拉式队列删除；
 *  细分信息由 engine 的 on_text 事件携带，插件侧按 type 自行过滤。 */
void NeoPushChatTyped    (const char* player, const char* msg, uint8_t textType);
void NeoPushCommandOutput(const char* retrieverID, uint32_t success_count,
                          const char* messages_json);

/* --- ItemStackRequest / ItemStackResponse 事务（M25）---
 * ItemStackResponse(148) 到达时由 CallbackManager 转发整包负载（不含包 ID）。
 * 有事务在等（DropItemFromHotBar / RenameItemWithAnvil）则交付并唤醒；否则丢弃。
 * 解析放在 NeoLib.cpp 内部，故本头文件只需 POD 参数。 */
void NeoOnItemStackResponsePacket(const uint8_t* body, int32_t len);

/* --- 容器槽位改写（ItemStackRequest 147，engine.itemStackMove / itemTransfer 的正式路径）---
 * 参数：
 *   windowId/containerId  已打开窗口及其 FullContainerName.container_id（InventoryContent 下发）
 *   srcSlot/srcStackId    源槽位与其 stack network id
 *   count                 转移数量
 *   newItem               nullptr = 纯移动；否则 SlotItem*（改写后的物品，含 NBT）
 *   dstSlot/dstStackId    目标槽位与其当前 stack network id（空槽 = 0）
 *   craftOutputContainer  created_output 容器 id（网易端为 61，Bedrock 为 60）
 *   timeoutMs             等 ItemStackResponse(148) 的超时
 * 输出（可为 nullptr）：
 *   outStatus             服务端 status（0 = ok，其他 = error，-1 = 超时/未收到）
 *   outNewStackId         目标槽位的新 stack network id（0 = 空/响应未给出）
 *   outRespContainerId    响应里第一个容器的 container id
 * 返回 nullptr = 成功（status=0）；否则错误串，调用方 free()。
 */
char* NeoContainerSlotRequest(uint8_t windowId, uint8_t containerId, uint8_t srcSlot,
                              int32_t srcStackId, uint8_t count, const void* newItem,
                              uint8_t dstSlot, int32_t dstStackId,
                              int32_t craftOutputContainer, int32_t timeoutMs,
                              int32_t* outStatus, int32_t* outNewStackId,
                              int32_t* outRespContainerId);

/* --- 通用跨容器物品转移（ItemStackRequest 147）---
 * 与 NeoContainerSlotRequest 的区别：源容器与目标容器**可以不同**
 * （如 箱子 container(7) -> 背包 combined_hotbar_inventory(12)）。
 *
 * 两种形态（与上游 PhoenixBuilder 的铁砧流程同构）：
 *   newItem == nullptr → 纯移动：Take(src -> dst)
 *   newItem != nullptr → 上报自定义结果：
 *        CraftResultsDeprecated(ResultItems={newItem})
 *      + Consume(src)
 *      + Place(created_output 的 0x32 槽 -> dst)
 *   ⚠ 服务端只在「合成类界面」（铁砧/工作台/附魔台…）打开时允许 craft 动作；
 *     在箱子窗口发 craft_results 会被回 status=3（ActionRequestNotAllowed）。
 *
 * 参数：
 *   srcContainer/srcSlot/srcStackId  源容器 id、槽位、该槽 stack network id
 *   dstContainer/dstSlot/dstStackId  目标容器 id、槽位、该槽当前 stack network id（空槽 = 0）
 *   count                            转移/消耗数量（u8）
 *   newItem                          nullptr = 纯移动；否则 SlotItem*（新结果物品，含 NBT）
 *   craftOutContainer                created_output 容器 id（网易端 61，Bedrock 60）
 *   timeoutMs                        等 ItemStackResponse(148) 的超时
 * 输出（可为 nullptr）：
 *   outStatus                        服务端 status（0 = ok；-1 = 超时/未收到）
 *   outDstStackId                    响应里目标槽的新 stack network id（0 = 空/未给出）
 *   outSrcStackId                    响应里源槽的 stack network id（被消耗后通常为 0）
 * 返回 nullptr = 事务已送达（**即使 status != 0**，由调用方读 outStatus 判断）；
 * 否则为传输层错误串（未连接/超时等），调用方 free()。
 */
char* NeoItemStackTransfer(uint8_t srcContainer, uint8_t srcSlot, int32_t srcStackId,
                           uint8_t dstContainer, uint8_t dstSlot, int32_t dstStackId,
                           uint8_t count, const void* newItem,
                           int32_t craftOutContainer, int32_t timeoutMs,
                           int32_t* outStatus, int32_t* outDstStackId,
                           int32_t* outSrcStackId);

/* --- 批量搬运：一个 ItemStackRequest(147) 包里放 N 条独立 Take ---
 * 每条 = srcContainer 的 srcSlots[i] → dstContainer 的 dstSlots[i]，互不依赖，
 * 一次发包、一次等齐（实测单条往返 ≈90ms，27 条逐个发就白烧 2.4s）。
 * outStatus / outDstStackId / outSrcStackId 都是长度 n 的数组，逐条回填。
 * 返回 nullptr = 已送达（单条被拒看 outStatus[i]），否则为传输层错误串（调用方 free）。
 */
char* NeoItemStackTransferBatch(uint8_t srcContainer, uint8_t dstContainer,
                                const int32_t* srcSlots, const int32_t* srcStackIds,
                                const int32_t* dstSlots, const int32_t* dstStackIds,
                                const int32_t* counts, int32_t n, int32_t timeoutMs,
                                int32_t* outStatus, int32_t* outDstStackId,
                                int32_t* outSrcStackId);

/* --- 改名 + 沉包 合并成一次往返（窗口必须已开着）---
 * 与 RenameItemWithAnvilEx2 的单件原子改名同构，只有最后一跳不同：
 *   Take(12/slot) -> Optional(过滤文本) -> Consume(铁砧输入 1) -> Place(created_output 0x32 -> 12/dstSlot)
 * 即「改名后的物品直接落进背包空格」，省掉紧跟其后的 stashHotbar（12→12 的 Take）那次往返。
 * dstSlot 必须在 9~35（背包），并且调用方要保证该格空着。
 * outStatus：改名那条没成功就是改名的 status，否则是沉包那条的 status（0 = 两跳都成功）。
 * outDstStackId：沉包成功后该背包槽的新 stack id（沉包失败则为 0）。
 * outSrcStackId：改名成功后**原快捷栏槽**的新 stack id —— 沉包那条失败时物品仍在这里，
 *                插件要靠它接着做 stashHotbar（不能拿改名前的旧 sid 去搬）。
 * 返回 nullptr = 已送达；否则为传输层错误串（"no open anvil window" = 窗口没开，退回 Ex2）。
 */
char* NeoRenameStashAnvil(int32_t anvilX, int32_t anvilY, int32_t anvilZ,
                          int32_t slot, int32_t stackId, uint8_t count,
                          const char* name, int32_t dstSlot, int32_t timeoutMs,
                          int32_t* outStatus, int32_t* outDstStackId,
                          int32_t* outSrcStackId);

/* --- 在合成类界面里把自定义 NBT 物品「造」出来（3 条请求，同一个包）---
 * 结构与 RenameItemWithAnvil（neomega c_api 移植，本服务端已验证可用）同构：
 *   rPut   Place   背包槽(invSlot) -> 界面输入槽(inputContainer/inputSlot)
 *   rCraft CraftResultsDeprecated(ResultItems={newItem})
 *          + Consume(输入槽, StackID = rPut 的 request id)
 *          + Place(created_output 的 0x32 槽 -> 背包槽(invSlot), StackID = rCraft 的 request id)
 *   rUndo  Place   输入槽 -> 背包槽（rCraft 被拒时服务端会把物品放回，成功时无副作用）
 *
 * ⚠ 不能写成「单请求 Take + Craft + Consume + Place」：实测该写法在铁砧窗口
 *   整包被回 status=3 ActionRequestNotAllowed。本服务端按原版客户端的节奏校验，
 *   必须拆成 3 条独立 ItemStackRequest 放进同一个 ItemStackRequest(147) 包；
 *   跨请求的 stack id 链由「request id 即搬动堆栈的 network id」规则衔接。
 *
 * 参数：inputContainer/inputSlot 界面输入容器与槽位（网易端铁砧 = 0/1，工作台 = 13/0）
 *       invSlot                 背包（container 12）里放物品的槽位，需已空出
 *       invStackId              该槽里物品当前的 stack network id
 *       count                   数量（u8）
 *       newItem                 SlotItem*（造出来的结果物品，含新 NBT）
 * 输出：outStatus / outInvStackId（背包槽当前的 stack id；失败时也给出，供插件回搬）
 * 返回 nullptr = 已送达（status 由调用方读）；否则为传输层错误串。
 */
char* NeoEnchantViaScreen(uint8_t inputContainer, uint8_t inputSlot,
                          uint8_t invSlot, int32_t invStackId, uint8_t count,
                          const void* newItem, int32_t craftOutContainer,
                          int32_t timeoutMs, int32_t* outStatus,
                          int32_t* outInvStackId);

/* 收包热路径钩子：仅在 ListenAllPackets() 生效期间为真。
 * 未监听时内部只做一次原子读，无锁、无分配，可直接放在 HandlePacket 里。
 * 第 84 轮：NeoOmegaNotifyRawPacket 已删除 —— ConnectInstance 收包处直接
 * engine.trigger("on_any_packet", packetId, payload)。 */
uint8_t NeoOmegaListenAllPacketsActive(void);

/* --- 其它状态 --- */
void NeoSetSetting     (const char* key, const char* value);
void NeoSetBotBasicInfo(const char* json);
void NeoSetBotExtendInfo(const char* json);
void NeoSetPacketNameIdMapping(const char* json);

/* --- 工具 --- */
/* 16 字节 UUID -> 36 字符带连字符字符串；out37 需至少 37 字节 */
void NeoUuid36FromBytes(const uint8_t* bytes16, char* out37);
/* UTF-8 十六进制（大写） */
void NeoUpperHex16(const uint8_t* bytes16, char* out33);


#ifdef __cplusplus
}
#endif
