// engine_container.cpp —— engine 模块的容器 / 物品事务接口，从 engine.cpp 拆出。
#include <Python.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// 先包含会引入 <windows.h> 的链路，避免 PacketBase.h 的 `using namespace std;`
// 与 Windows SDK 的 byte 冲突（同 engine.cpp 的包含顺序）。
#include "ConnectInstance.h"
#include "ClientInstance.h"
#include "Logger.h"
#include "Core/TimeUtils.h"      // NowMs()：全工程唯一的单调时钟实现
#include "BlockActorData.h"
#include "BlockDataStore.h"
#include "ContainerClose.h"
#include "ContainerOpen.h"
#include "ErrorPython.h"
#include "InventoryContent.h"
#include "InventoryTransaction.h"
#include "InventoryTransactionNormal.h"
#include "Logger.h"
#include "NeoLib.h"
#include "PlayerHotBar.h"
#include "Packets/MobEquipment.h"
#include "Py3Compat.h"
#include "SubChunkClient.h"
#include "engine_internal.h"
#include "engine_module_parts.h"


// 交互链固定间隔（ms）：选槽→点击、以及两次 PlayerAuthInput 之间。
// 5ms 是实测能稳定开窗的下限；0 会让服务端把两次 auth 合并成一次、56 包被判没点过。
static constexpr int kCloseSettleMs = 40;
static constexpr int kHotbarSettleMs = 12;
// 两次 PlayerAuthInput 之间、以及切手持后等选中槽真正生效的间隔。
// 5ms 太短：服务端还没把 PlayerHotBar 处理完，随后的 /enchant 就会打到旧槽
// （实测同箱第二件的附魔落到第一件上）。20ms 是实测能稳定生效的下限。
static constexpr int kAuthGapMs = 20;

// 定义在本文件后面（EngineServerSelectedSlot）：服务端当前真实选中槽。
// 点击前先查它：已经选中目标槽就不必再发 PlayerHotBar、也不用等选槽生效。
int EngineServerSelectedSlot();

// 手持账本：最近一次广播出去的快捷栏槽与物品。
// 定义在文件最前：openContainer / clickBlock 发包后也要同步它，否则收包线程的
// EngineResyncHeldItem 会按旧账本重发 PlayerHotBar，把选中槽抢回上一件。
static std::mutex s_heldMutex;
static int s_heldSlot = -1;      // 最近一次广播的快捷栏槽；-1 = 从未广播过
static SlotItem s_heldItem{};    // 最近一次广播出去的物品

// 把方块实体 NBT 里的 `Items` 列表拼成结构化数组。
static PyObject* BuildItemsFromBlockActor(const std::map<std::string, std::string>& fields) {
    PyObject* list = PyList_New(0);
    if (!list) return NULL;
    for (int i = 0; i < 256; ++i) {
        std::string base = "Items.[" + std::to_string(i) + "]";
        std::map<std::string, std::string>::const_iterator itName = fields.find(base + ".Name");
        if (itName == fields.end()) break;          // Items 数组是连续的，断了就结束

        PyObject* e = PyDict_New();
        if (!e) break;
        dict_set_item(e, "slot",   PyLong_FromLong(flat_int(fields, base + ".Slot", i)));
        dict_set_item(e, "name",   PyTextFromUtf8(itName->second.c_str()));
        dict_set_item(e, "count",  PyLong_FromLong(flat_int(fields, base + ".Count", 1)));
        dict_set_item(e, "damage", PyLong_FromLong(flat_int(fields, base + ".Damage", 0)));
        if (PyList_Append(list, e) != 0) { Py_DECREF(e); break; }
        Py_DECREF(e);
    }
    return list;
}

static PyObject* open_container(PyObject* self, PyObject* args) {
    int x = 0, y = 0, z = 0;
    const char* blockName = nullptr;
    const char* statesJson = nullptr;
    PyObject* runtimeIdObj = NULL;
    if (!PyArg_ParseTuple(args, "iii|zzO", &x, &y, &z, &blockName, &statesJson, &runtimeIdObj)) {
        return NULL;
    }
    long long providedRuntimeID = 0;
    if (runtimeIdObj && runtimeIdObj != Py_None) {
        providedRuntimeID = PyLong_AsLongLong(runtimeIdObj);
        if (providedRuntimeID == -1 && PyErr_Occurred()) return NULL;
    }
    std::shared_ptr<ConnectInstance> inst = get_connect_or_null();
    if (!inst) {
        SetNotReadyError();
        return NULL;
    }

    // 只用服务器确认过的位置：未确认时读到的是 0/陈旧值，直接带进包会让服务器拒绝或瞬移。
    ClientInstance::Lease lease;
    ClientInstance* ci = g_client_instance;
    if (ci && ci->getLocalPlayer()) {
        lease = ci->acquireLease();
        if (!lease) ci = nullptr;   // 已在退役流程中：按「未就绪」处理
    }
    LocalPlayer* lp = ci ? ci->getLocalPlayer() : nullptr;
    const LocalPlayerSnapshot player = lp ? lp->GetSnapshot() : LocalPlayerSnapshot{};
    if (!player.positionAvailable) {
        SetApiError(ApiNotReadyError, "server-confirmed player position is not available");
        return NULL;
    }
    if (player.entityRuntimeID == 0) {
        // 本机玩家 runtime id 为 0 = 「尚未登录 / 已断线」的哨兵值，此时任何点击都无意义
        SetApiError(ApiNotReadyError, "player runtime id is not available");
        return NULL;
    }

    // ④ 被点方块的 runtime id。解析顺序：
    // 注意 states 为 "{}" 时表示插件只知道方块名（BlockActorData 兜底），不能按名字猜。
    uint32_t blockRuntimeID = 0;
    bool haveRuntimeID = false;
    uint32_t cacheHash = 0;
    std::string cacheName, cacheStates;
    const bool cacheHit = SubChunkClient::TryGetCachedBlockHash(x, y, z, cacheHash, cacheName, cacheStates);
    LOG(LOG_VERBOSE, "[openContainer] cache ", cacheHit ? "HIT" : "MISS", " hash=", cacheHash,
        " name=", cacheName, " states=", cacheStates);

    const std::string wantName = blockName ? blockName : "";
    const std::string statesStr = statesJson ? statesJson : "";
    // 缓存里该坐标的方块名与调用方声明的不一致 = 陈旧/错位条目（实测出现过：箱子坐标上
    // 缓存着 minecraft:grass_block）。用它的名字反查注册表会得到一个**合法但错误**的 hash，
    // 服务端只会静默忽略这次点击（不断线、也不开窗），比「解析不出来」更难排查 —— 必须丢弃。
    const bool cacheNameConflict =
        cacheHit && !cacheName.empty() && !wantName.empty() && cacheName != wantName;
    if (cacheNameConflict) {
        LOG(LOG_WARN, "[openContainer] stale cache at (", x, ",", y, ",", z, "): cached=", cacheName,
            " expected=", wantName, " -> ignore cached hash");
    }

    if (providedRuntimeID > 0 && providedRuntimeID <= 0xFFFFFFFFLL) {
        // 插件从 get_subchunk_blocks 的 palette hash 原样透传：最可靠，零查询。
        blockRuntimeID = (uint32_t)providedRuntimeID;
        haveRuntimeID = true;
    }
    if (!haveRuntimeID && blockName && !statesStr.empty() && statesStr != "{}") {
        haveRuntimeID = TryGetBlockRuntimeIDByNameAndStates(blockName, statesJson, blockRuntimeID);
    }
    if (!haveRuntimeID && !cacheNameConflict) {
        Py_BEGIN_ALLOW_THREADS
        haveRuntimeID = TryGetBlockRuntimeIDByBlockPos((int64_t)x, (int64_t)y, (int64_t)z, blockRuntimeID);
        Py_END_ALLOW_THREADS
    }

    // 候选 runtime id：
    const bool providedOk = (providedRuntimeID > 0 && providedRuntimeID <= 0xFFFFFFFFLL);
    const bool hashFromServer = providedOk || (cacheHit && !cacheNameConflict && cacheHash != 0);
    std::vector<uint32_t> candidates;
    if (hashFromServer) {
        blockRuntimeID = providedOk ? (uint32_t)providedRuntimeID : cacheHash;
        candidates.push_back(blockRuntimeID);
    } else {
        // 先用「名字+状态」反查出的那个（可能不准，但顺序放在最前能省一次点击）
        if (haveRuntimeID) candidates.push_back(blockRuntimeID);
        std::string nameForEnum = wantName;
        if (nameForEnum.empty() && cacheHit && !cacheNameConflict) nameForEnum = cacheName;
        std::vector<uint32_t> all;
        if (!nameForEnum.empty()) SubChunkClient::CollectHashesByName(nameForEnum, all);
        for (size_t i = 0; i < all.size(); ++i) {
            if (std::find(candidates.begin(), candidates.end(), all[i]) == candidates.end()) {
                candidates.push_back(all[i]);
            }
        }
        if (candidates.empty()) {
            LOG(LOG_WARN, "[openContainer] block runtime id unresolved at (", x, ",", y, ",", z,
                ") name=", blockName ? blockName : "(none)", " states=",
                statesJson ? statesJson : "(none)", " -> send block_runtime_id=0");
            candidates.push_back(0);
        } else {
            LOG(LOG_VERBOSE, "[openContainer] no server palette hash, try ", (int)candidates.size(),
                " state variant(s) of ", nameForEnum.empty() ? "(unknown)" : nameForEnum.c_str(),
                " first=", candidates[0]);
        }
    }

    // ③ 手持物品：优先切到**空手**的快捷栏槽再点方块。
    // ⚠ 「镜像说是空气」≠「服务端真的是空手」：ItemStackResponse(148) 只回 StackID/Count，
    std::vector<SlotItem> inv;
    const bool haveInv = BlockDataStore::GetInventory(inv) && !inv.empty();
    std::vector<uint8_t> verifiedEmpty;   // 确定空的快捷栏槽
    std::vector<uint8_t> maybeEmpty;      // 空气但带 stack id：服务端可能有物品
    if (haveInv) {
        for (uint8_t s = 0; s < 9 && static_cast<size_t>(s) < inv.size(); ++s) {
            const SlotItem& slotItem = inv[s];
            if (!slotItem.IsAir()) continue;
            if (slotItem.HasStackID && slotItem.StackID != 0) maybeEmpty.push_back(s);
            else verifiedEmpty.push_back(s);
        }
    }
    uint8_t heldSlot = verifiedEmpty.empty() ? 0 : verifiedEmpty[0];
    SlotItem held{};
    if (haveInv && static_cast<size_t>(heldSlot) < inv.size()) held = inv[heldSlot];

    // 点击尝试序列。规则（与 PhoenixBuilder ClickBlock 同口径，本服实测）：
    // InventoryTransaction.HeldItem 必须与**服务端该槽的真实内容**一致；
    // ★ 只用空手槽 ★
    // 手持真实物品点方块会被服务端当成一次「使用物品」，实测会让背包里那件
    // 物品在随后的重发里消失（16:38:35 日志：拿鞘翅点铁砧后槽 2 变空）。
    // 插件侧始终留有空手槽（快捷栏槽 1 专用），这里不必再拿有物品的槽兜底。
    struct HeldAttempt { uint8_t slot; SlotItem item; };
    std::vector<HeldAttempt> heldAttempts;
    std::vector<uint8_t> attemptedSlots;
    auto pushHeldAttempt = [&attemptedSlots, &heldAttempts](uint8_t s, const SlotItem& item2) {
        if (std::find(attemptedSlots.begin(), attemptedSlots.end(), s) != attemptedSlots.end()) return;
        attemptedSlots.push_back(s);
        heldAttempts.push_back(HeldAttempt{ s, item2 });
    };
    for (size_t i = 0; i < verifiedEmpty.size(); ++i) pushHeldAttempt(verifiedEmpty[i], SlotItem{});
    for (size_t i = 0; i < maybeEmpty.size(); ++i) pushHeldAttempt(maybeEmpty[i], SlotItem{});
    for (uint8_t s = 0; s < 9; ++s) pushHeldAttempt(s, SlotItem{});

    const BlockPos pos{ x, y, z };

    InventoryTransaction it;
    it.ActionType     = 0;        // click_block
    it.BlockPosition  = pos;
    it.BlockFace      = 0;        // 参考实现 ClickBlock 固定 0
    it.HotbarSlot     = heldSlot; // 每次尝试前覆盖
    it.HeldItem       = held;     // 每次尝试前覆盖
    it.BlockRuntimeID = 0;        // 每个候选点击前写入
    it.PlayerPosition = player.position;
    it.WorldPosition  = Vec3{ (float)x + 0.5f, (float)y + 0.5f, (float)z + 0.5f };

    LOG(LOG_VERBOSE, "[openContainer] pos=(", x, ",", y, ",", z, ") block=",
        blockName ? blockName : "(none)", " states=", statesJson ? statesJson : "(none)",
        " candidates=", (int)candidates.size(),
        " entityRuntimeID=", (long long)player.entityRuntimeID,
        " heldSlot=", (int)heldSlot, " heldNetworkID=", held.NetworkID,
        " heldCount=", held.Count, " invKnown=", haveInv ? 1 : 0,
        " verifiedEmpty=", (int)verifiedEmpty.size(),
        " heldTries=", (int)heldAttempts.size());

    // ⚠ 「清该坐标的陈旧映射」**必须排在「列窗口并关窗」之后**（见下面 Py_BEGIN_ALLOW_THREADS

    // 服务端处理点击是异步的：ContainerOpen(46) 定 window_id，InventoryContent(49) 定槽位。
    ContainerOpenInfo opened{};
    std::vector<SlotItem> openedSlots;
    bool alive = true;
    bool openedOk = false;

    // 释放 GIL：投递可能因高水位背压等待，持有 GIL 会冻结所有 Python 线程（含事件回调）
    Py_BEGIN_ALLOW_THREADS
    // 上一次开箱留下的窗口如果不关，服务端会认为玩家仍在容器内，对新的点方块包
    {
        // ① 只读诊断：该坐标是否还挂着上一次开出来的窗口（只看不删，删在 ③）
        ContainerOpenInfo stale{};
        std::vector<SlotItem> staleSlots;
        if (BlockDataStore::GetContainerAt(pos, stale, staleSlots)) {
            LOG(LOG_WARN, "[openContainer] stale window ", (int)stale.WindowID, " at (", x, ",", y,
                ",", z, ") -> close before clicking");
        }
        // ② 关掉本客户端所有还开着的窗口（含 ① 里那个）：必须先列再删
        std::vector<ContainerOpenInfo> openWindows;
        BlockDataStore::ListOpenWindows(openWindows);
        bool closedAny = false;
        for (size_t i = 0; i < openWindows.size(); ++i) {
            if (openWindows[i].WindowID == BlockDataStore::kWindowPlayerInventory) continue;   // 0 = 玩家自身背包，不是开出来的窗口
            ContainerClose cc;
            cc.WindowID      = (uint8_t)openWindows[i].WindowID;
            cc.ContainerType = (uint8_t)openWindows[i].WindowType;
            cc.ServerSide    = false;
            inst->WritePacket(cc);
            BlockDataStore::RemoveWindow(cc.WindowID);
            closedAny = true;
            LOG(LOG_VERBOSE, "[openContainer] close previous window=", (int)cc.WindowID,
                " type=", (int)cc.ContainerType, " at (", openWindows[i].Position.x, ",",
                openWindows[i].Position.y, ",", openWindows[i].Position.z,
                ") before clicking");
        }
        // ③ 清掉该坐标的陈旧映射与内容：否则第一次点击后的轮询会立刻命中旧数据 →
        BlockDataStore::ForgetContainerAt(pos);
        // 关窗后等一下再点：服务端要先处理 ContainerClose 才会把新窗分配下来，
        // 不等会拿到旧 WindowID，内容包（49）被记到已经关掉的窗口上。
        // ★ 只有真的发过关窗包才需要等 ★：平时这里没有窗口可关，等 40ms 纯属白等
        // （openContainer 每件物品都调一次，导入时就是每件多 40ms）。
        if (closedAny) {
            std::this_thread::sleep_for(std::chrono::milliseconds(kCloseSettleMs));
        }
    }
    // 真实发出的点击次数（candidates.size() 只是「最优状态下会试几个 hash」：
    // 换手持槽重试时只试 1 个 hash，日志里写 candidates.size() 会低估失败代价）。
    int clicksTried = 0;
    for (size_t h = 0; alive && !openedOk && h < heldAttempts.size(); ++h) {
        const uint8_t clickSlot = heldAttempts[h].slot;
        const SlotItem clickItem = heldAttempts[h].item;

        it.HotbarSlot = (int)clickSlot;
        it.HeldItem   = clickItem;
        // 服务端已经选中这一格：不再发 PlayerHotBar、也不等选槽生效
        // （这一格是它自己 48 回包确认过的，可信）。每件物品能省一次
        // MobEquipment + 12ms 硬等待。
        if (EngineServerSelectedSlot() != (int)clickSlot) {
            PlayerHotBar hb;
            hb.SelectedSlot = clickSlot;
            hb.WindowID     = 0;
            hb.SelectSlot   = true;
            inst->WritePacket(hb);
            // 选槽后才发点击：服务端先处理 PlayerHotBar 再收 InventoryTransaction，
            // 不等这一下，点击会带错手持物被静默丢弃。
            std::this_thread::sleep_for(std::chrono::milliseconds(kHotbarSettleMs));
        }
        // 同步手持账本：收包线程的 resync 会按账本重发 PlayerHotBar，
        // 账本落后时会把这次点击的选中槽抢回去，点击随即被判「没点过」。
        {
            std::lock_guard<std::mutex> lock(s_heldMutex);
            s_heldSlot = (int)clickSlot;
            s_heldItem = clickItem;
        }
        alive = ci ? ci->IsAlive() : true;
        LOG(LOG_VERBOSE, "[openContainer] send PlayerHotBar(slot=", (int)clickSlot,
            ") alive=", alive);

        // 换槽重试（h>0）只试最优 hash：这时大概率是槽位猜错而不是 hash 错，
        // 每个槽都枚举全部状态变体会把失败耗时放大到好几秒。
        for (size_t a = 0; alive && !openedOk && a < candidates.size(); ++a) {
            if (h > 0 && a > 0) break;
            // 每次尝试前刷新玩家坐标：两次尝试之间服务端可能已下发 CorrectPlayerMovePrediction，
            // 若继续沿用函数入口处抓的旧坐标，后续点击会被当成「位置不符」静默丢弃
            // （16:38 实测：第 1 次点击后服务端纠正了坐标，剩下 3 次全部 opened=0）。
            if (lp) {
                auto snap = lp->GetSnapshot();
                if (snap.positionAvailable) it.PlayerPosition = snap.position;
            }
            it.BlockRuntimeID = (int32_t)candidates[a];   // 线上按 varuint32 写，位模式不变
            // 日志里带上该 hash 对应的方块名/状态：失败时一眼看出「试的是哪个朝向」。
            std::string variantName, variantStates;
            SubChunkClient::GetBlockNameByHash(candidates[a], variantName, variantStates);
            LOG(LOG_VERBOSE, "[openContainer] click heldSlot=", (int)clickSlot, " (",
                (int)(h + 1), "/", (int)heldAttempts.size(), ") heldNet=", clickItem.NetworkID,
                " heldCnt=", (int)clickItem.Count, " heldStack=", clickItem.StackID,
                " hash ", (int)(a + 1), "/",
                (int)candidates.size(), " runtimeID=", candidates[a], " (", variantName, " ",
                variantStates, ") hex=", HexEncode(it.Serializ()));
            inst->WritePacket(it);
            ++clicksTried;
            // 参考实现：点击结果必须由 PlayerAuthInput 提交给服务端，且连发两次。
            // 心跳默认关（A3）：updateLocalPlayerStateOnServer 当场同步推一帧；心跳开时只是标记入队（B6）。
            // 连发两次是协议要求（v1.20.50 起）；中间留一点间隔，否则被合并成一次。
            if (ci) ci->updateLocalPlayerStateOnServer();
            std::this_thread::sleep_for(std::chrono::milliseconds(kAuthGapMs));
            if (ci) ci->updateLocalPlayerStateOnServer();
            // 逐个变体等开窗：错误变体既不断线也不开窗，正确变体通常 1~3 tick 内回 ContainerOpen。
            const int maxWait = (h == 0) ? 300 : 160;
            const auto waitT0 = std::chrono::steady_clock::now();
            openedOk = BlockDataStore::WaitContainerAt(pos, opened, openedSlots, maxWait);
            const int waited = (int)std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - waitT0).count();
            alive = ci ? ci->IsAlive() : true;
            LOG(LOG_VERBOSE, "[openContainer] attempt heldSlot=", (int)clickSlot,
                " hashIdx=", (int)(a + 1), " alive=", alive, " opened=", openedOk,
                " waitedMs=", waited);
        }
    }
    if (!openedOk) {
        // 失败时的关键诊断：服务端视角的玩家坐标与到方块的距离。
        // 距离过大、或刚刚被 CorrectPlayerMovePrediction 纠正过，都是被静默拒绝的常见原因。
        Vec3 finalPos = player.position;
        if (lp) {
            auto snap = lp->GetSnapshot();
            if (snap.positionAvailable) finalPos = snap.position;
        }
        const float dx = finalPos.x - ((float)x + 0.5f);
        const float dy = finalPos.y - ((float)y + 1.0f);
        const float dz = finalPos.z - ((float)z + 0.5f);
        // 带上方块坐标与真实点击次数：只报 playerPos+距离时，日志里根本看不出
        // 到底是哪一块开不出来（本次就是两个展示框被当成容器点，白等 9s）。
        LOG(LOG_WARN, "[openContainer] click rejected after ", clicksTried, " click(s): block=(",
            (int)x, ",", (int)y, ",", (int)z, ") playerPos=(",
            finalPos.x, ",", finalPos.y, ",", finalPos.z, ") distToBlock=",
            std::sqrt(dx * dx + dy * dy + dz * dz));
    }
    Py_END_ALLOW_THREADS

    if (!alive) {
        SetApiError(ApiDisconnectedError,
                    "disconnected while clicking block: see [openContainer] log to identify the rejected packet");
        return NULL;
    }

    LOG(LOG_VERBOSE, "[openContainer] opened=", openedOk, " window=", (int)opened.WindowID,
        " type=", (int)opened.WindowType, " slots=", (int)openedSlots.size());

    PyObject* dict = PyDict_New();
    if (!dict) return NULL;
    dict_set_item(dict, "x", PyLong_FromLong(x));
    dict_set_item(dict, "y", PyLong_FromLong(y));
    dict_set_item(dict, "z", PyLong_FromLong(z));
    // success 必须反映**服务端是否真的回了 ContainerOpen**：调用方（.界面附魔）靠它
    // 判断「按这个名字点开了没」，用来在扫描不到方块时按名字逐个试开铁砧/工作台。
    // 旧实现恒为 1，会让「点了但没开」被当成成功。
    dict_set_item(dict, "success", PyBool_FromLong(openedOk ? 1 : 0));

    // 注意：PyDict_New 失败返回 NULL，而 dict_set_item 对 NULL 是安全的（会归还 value 并
    // 清异常）—— 但子字典内部对象仍会被逐个构造，故显式判空避免无谓开销。
    std::vector<uint8_t> rawNbt;
    std::map<std::string, std::string> fields;
    const bool haveActor = BlockDataStore::GetBlockActor(BlockPos{ x, y, z }, rawNbt, fields);
    {
        // 这一行是「方案②是否可行」的唯一判据：blockActor=0 表示服务端根本没给这个箱子
        // 下发 BlockActorData(56)，物品名只能改走 ItemRegistry(162)。
        std::map<std::string, std::string>::const_iterator itCnt = fields.find("Items");
        std::map<std::string, std::string>::const_iterator itNm  = fields.find("Items.[0].Name");
        LOG(LOG_VERBOSE, "[openContainer] blockActor=", haveActor, " nbtBytes=", (int)rawNbt.size(),
            " items=", (itCnt != fields.end() ? itCnt->second.c_str() : "-"),
            " first=", (itNm != fields.end() ? itNm->second.c_str() : "-"));
    }
    if (haveActor) {
        PyObject* bd = PyDict_New();
        PyObject* nbt = bd ? PyDict_New() : NULL;
        if (bd && nbt) {
            for (const auto& kv : fields) {
                dict_set_item(nbt, kv.first.c_str(), PyTextFromUtf8(kv.second.c_str()));
            }
            dict_set_item(bd, "nbt", nbt);
            dict_set_item(bd, "nbt_len", PyLong_FromLong((long)rawNbt.size()));
            dict_set_item(bd, "raw_nbt", PyTextFromUtf8(HexEncode(rawNbt).c_str()));
            // items：真实物品名（minecraft:xxx）只能从这里拿，槽位里只有数字 NetworkID
            PyObject* items = BuildItemsFromBlockActor(fields);
            if (items) dict_set_item(bd, "items", items);
            dict_set_item(dict, "block_data", bd);
        } else {
            // 构造失败：归还已建的，退回 None 占位；其余字段已建好，不整体失败
            Py_XDECREF(nbt);
            Py_XDECREF(bd);
            PyErr_Clear();
            Py_INCREF(Py_None);
            dict_set_item(dict, "block_data", Py_None);
        }
    } else {
        Py_INCREF(Py_None);
        dict_set_item(dict, "block_data", Py_None);
    }

    // cached container contents for this block (from a previous open)
    ContainerOpenInfo info;
    std::vector<SlotItem> slots;
    if (BlockDataStore::GetContainerAt(BlockPos{ x, y, z }, info, slots)) {
        PyObject* cont = PyDict_New();
        // 判空而非直接解引用：原先 cont 为 NULL 时下面三行 dict_set_item 会静默
        // 丢弃字段（helper 内判空），随后 PyList_SetItem 仍照常执行 ——
        // 结果是"块数据丢失但函数看似成功"。这里改为显式退回 None 占位。
        if (!cont) {
            PyErr_Clear();
            Py_INCREF(Py_None);
            dict_set_item(dict, "container", Py_None);
            return dict;
        }
        dict_set_item(cont, "window_id", PyLong_FromLong(info.WindowID));
        dict_set_item(cont, "window_type", PyLong_FromLong(info.WindowType));
        // 服务端 ContainerOpen 里的真实容器 ID：箱子多为 7，潜影盒等可能不同。
        // Python 侧 itemTransfer 硬编码 7 会对潜影盒回 status=50，这里暴露出来修正。
        dict_set_item(cont, "container_id", PyLong_FromLong(info.HasContainerID ? info.ContainerID : 0));
        dict_set_item(cont, "entity_unique_id", PyLong_FromLongLong(info.EntityUniqueID));
        PyObject* slotList = PyList_New((Py_ssize_t)slots.size());
        if (!slotList) { Py_DECREF(cont); Py_DECREF(dict); return NULL; }
        for (size_t i = 0; i < slots.size(); ++i) {
            const SlotItem& s = slots[i];
            PyObject* sd = PyDict_New();
            if (!sd) { Py_DECREF(slotList); Py_DECREF(cont); Py_DECREF(dict); return NULL; }
            dict_set_item(sd, "network_id", PyLong_FromLong(s.NetworkID));
            dict_set_item(sd, "count", PyLong_FromLong(s.Count));
            dict_set_item(sd, "metadata", PyLong_FromLong(s.Metadata));
            dict_set_item(sd, "block_runtime_id", PyLong_FromLong(s.BlockRuntimeID));
            dict_set_item(sd, "has_stack_id", PyBool_FromLong(s.HasStackID ? 1 : 0));
            dict_set_item(sd, "stack_id", PyLong_FromLong(s.StackID));
            dict_set_item(sd, "extra_hex", PyTextFromUtf8(HexEncode(s.Extra).c_str()));
            // PyList_SetItem 会**窃取** sd 的引用并返回错误码。原来不看返回值：
            // 失败（下标越界 / 列表变异）时 sd 已被窃取但槽位未写入，
            // 既漏了一份字典又留下一个 NULL 槽位，后续 PyList_Append/JSON 序列化都会崩。
            if (PyList_SetItem(slotList, (Py_ssize_t)i, sd) != 0) {
                Py_DECREF(sd);          // 官方语义：失败时调用方仍持有引用
                Py_DECREF(slotList);
                Py_DECREF(dict);
                return NULL;
            }
        }
        dict_set_item(cont, "slots", slotList);
        dict_set_item(dict, "container", cont);
    } else {
        Py_INCREF(Py_None);
        dict_set_item(dict, "container", Py_None);
    }

    return dict;
}

// engine.clickBlock(x, y, z [, block_name [, states_json [, settle_ms]]])
// 为什么需要它：openContainer 为了让插件能读容器内容，必须在点击后轮询
static int s_clickSlot = -1;      // 服务端当前认为的选中槽（-1 = 未知，下次必发 PlayerHotBar）
static PyObject* click_block(PyObject* self, PyObject* args) {
    (void)self;
    int x = 0, y = 0, z = 0;
    const char* blockName = nullptr;
    const char* statesJson = nullptr;
    // 默认 0：不再强制插入「选槽→点击」间隔，按发送顺序即可。
    int settle_ms = 0;
    if (!PyArg_ParseTuple(args, "iii|zzi", &x, &y, &z, &blockName, &statesJson, &settle_ms)) {
        return NULL;
    }
    std::shared_ptr<ConnectInstance> inst = get_connect_or_null();
    if (!inst) {
        SetNotReadyError();
        return NULL;
    }
    ClientInstance::Lease lease;
    ClientInstance* ci = g_client_instance;
    if (ci && ci->getLocalPlayer()) {
        lease = ci->acquireLease();
        if (!lease) ci = nullptr;
    }
    LocalPlayer* lp = ci ? ci->getLocalPlayer() : nullptr;
    const LocalPlayerSnapshot player = lp ? lp->GetSnapshot() : LocalPlayerSnapshot{};
    if (!player.positionAvailable) {
        SetApiError(ApiNotReadyError, "server-confirmed player position is not available");
        return NULL;
    }
    if (player.entityRuntimeID == 0) {
        SetApiError(ApiNotReadyError, "player runtime id is not available");
        return NULL;
    }

    // 被点方块的 runtime id：调用方给了名字+状态就精确反查；否则按坐标取服务端
    // palette hash；再不行按名字枚举全部变体（错误变体安全，漏掉正确变体才致命）。
    uint32_t cacheHash = 0;
    std::string cacheName, cacheStates;
    const bool cacheHit = SubChunkClient::TryGetCachedBlockHash(x, y, z, cacheHash, cacheName, cacheStates);
    const std::string wantName = blockName ? blockName : "";
    const std::string statesStr = statesJson ? statesJson : "";
    const bool cacheNameConflict =
        cacheHit && !cacheName.empty() && !wantName.empty() && cacheName != wantName;

    std::vector<uint32_t> candidates;
    const char* hashSource = "zero";
    uint32_t resolved = 0;
    if (!wantName.empty() && !statesStr.empty() && statesStr != "{}"
        && TryGetBlockRuntimeIDByNameAndStates(blockName, statesJson, resolved)) {
        candidates.push_back(resolved);
        hashSource = "name+states";
    }
    if (candidates.empty() && cacheHit && !cacheNameConflict && cacheHash != 0) {
        candidates.push_back(cacheHash);
        hashSource = "cache";
    }
    if (candidates.empty()) {
        std::string nameForEnum = wantName;
        if (nameForEnum.empty() && cacheHit && !cacheNameConflict) nameForEnum = cacheName;
        std::vector<uint32_t> all;
        if (!nameForEnum.empty()) SubChunkClient::CollectHashesByName(nameForEnum, all);
        for (size_t i = 0; i < all.size(); ++i) candidates.push_back(all[i]);
        if (!candidates.empty()) hashSource = "enum";
    }
    if (candidates.empty()) {
        candidates.push_back(0);          // 兜底：hash=0 服务端可能忽略，但不发就等于没点
    }

    // 手持物：优先确定空的快捷栏槽（IsAir 且无 stack id）。手里拿着东西点方块会被
    // 服务端静默忽略；空手点方块在任何情况下都合法。
    std::vector<SlotItem> inv;
    const bool haveInv = BlockDataStore::GetInventory(inv) && !inv.empty();
    uint8_t heldSlot = 0;
    SlotItem held{};
    if (haveInv) {
        bool found = false;
        for (uint8_t s = 0; s < 9 && static_cast<size_t>(s) < inv.size(); ++s) {
            const SlotItem& si = inv[s];
            if (si.IsVerifiedEmpty()) {
                heldSlot = s; held = si; found = true; break;
            }
        }
        if (!found && static_cast<size_t>(0) < inv.size()) held = inv[0];
    }
    const bool hotbarNeeded = (s_clickSlot != (int)heldSlot);

    InventoryTransaction it;
    it.ActionType     = 0;            // click_block
    it.BlockPosition  = BlockPos{ x, y, z };
    it.BlockFace      = 0;
    it.HotbarSlot     = heldSlot;
    it.HeldItem       = held;
    it.BlockRuntimeID = 0;            // 每个候选前覆盖
    it.PlayerPosition = player.position;
    it.WorldPosition  = Vec3{ (float)x + 0.5f, (float)y + 0.5f, (float)z + 0.5f };

    bool alive = true;
    Py_BEGIN_ALLOW_THREADS
    if (hotbarNeeded) {
        PlayerHotBar hb;
        hb.SelectedSlot = heldSlot;
        hb.WindowID     = 0;
        hb.SelectSlot   = true;
        inst->WritePacket(hb);
        s_clickSlot = (int)heldSlot;
        // 同步手持账本：否则收包线程的 EngineResyncHeldItem 会按旧槽重发
        // PlayerHotBar，把这次点击用的选中槽抢回去（点击随后被判没点过）。
        {
            std::lock_guard<std::mutex> lock(s_heldMutex);
            s_heldSlot = (int)heldSlot;
            s_heldItem = held;
        }
        // 选槽到达后才发点击：服务端先处理 PlayerHotBar 再收 InventoryTransaction。
        // 不等这一下，56 包会被判成「没点击过」而静默丢弃（告示牌整片空白）。
        std::this_thread::sleep_for(std::chrono::milliseconds(
            settle_ms > 0 ? settle_ms : kHotbarSettleMs));
        alive = ci ? ci->IsAlive() : true;
    }
    for (size_t a = 0; alive && a < candidates.size(); ++a) {
        if (lp) {
            auto snap = lp->GetSnapshot();
            if (snap.positionAvailable) it.PlayerPosition = snap.position;
        }
        it.BlockRuntimeID = (int32_t)candidates[a];
        inst->WritePacket(it);
        // 连发两次 PlayerAuthInput 是协议要求（v1.20.50 起必须两次）；两次之间留一点
        // 间隔，否则会被合并进同一帧、服务端按一次处理，点击不生效。
        if (ci) ci->updateLocalPlayerStateOnServer();
        std::this_thread::sleep_for(std::chrono::milliseconds(kAuthGapMs));
        if (ci) ci->updateLocalPlayerStateOnServer();
        alive = ci ? ci->IsAlive() : true;
        if (!alive) break;
        // 多候选变体（枚举到的不同状态哈希）之间留一点间隔：同一 tick 挤进一个
        // 数据报时服务端只处理第一条，后面的候选等于没发，命中率掉一半。
        if (a + 1 < candidates.size()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(
                settle_ms > 0 ? settle_ms : kHotbarSettleMs));
        }
    }
    Py_END_ALLOW_THREADS

    LOG(LOG_VERBOSE, "[clickBlock] pos=(", x, ",", y, ",", z, ") block=",
        blockName ? blockName : "(none)", " candidates=", (int)candidates.size(),
        " source=", hashSource, " heldSlot=", (int)heldSlot,
        " hotbar=", hotbarNeeded ? 1 : 0, " alive=", alive ? 1 : 0);

    PyObject* d = PyDict_New();
    if (!d) return NULL;
    dict_set_item(d, "x", PyLong_FromLong(x));
    dict_set_item(d, "y", PyLong_FromLong(y));
    dict_set_item(d, "z", PyLong_FromLong(z));
    dict_set_item(d, "success", PyBool_FromLong(alive ? 1 : 0));
    dict_set_item(d, "alive", PyBool_FromLong(alive ? 1 : 0));
    dict_set_item(d, "hash", PyLong_FromUnsignedLong(candidates.empty() ? 0u : candidates[0]));
    dict_set_item(d, "hashSource", PyTextFromUtf8(hashSource));
    dict_set_item(d, "heldSlot", PyLong_FromLong((long)heldSlot));
    dict_set_item(d, "hotbar", PyBool_FromLong(hotbarNeeded ? 1 : 0));
    dict_set_item(d, "candidates", PyLong_FromLong((long)candidates.size()));
    return d;
}

// engine.closeContainer(x, y, z) —— 主动关闭 (x,y,z) 上打开的容器窗口。
// 服务端不会因为客户端「不看了」自动关窗：窗口一直挂着，后续点方块/开新容器可能被直接忽略。
// 关闭后本地缓存只解除「坐标 -> 窗口」映射（内容一并丢弃），避免下一次开箱读到上一次的物品。
static PyObject* close_container(PyObject* self, PyObject* args) {
    int x = 0;
    int y = 0;
    int z = 0;
    if (!PyArg_ParseTuple(args, "iii", &x, &y, &z)) return NULL;
    std::shared_ptr<ConnectInstance> inst = get_connect_or_null();
    if (!inst) {
        SetNotReadyError();
        return NULL;
    }
    ContainerOpenInfo info{};
    std::vector<SlotItem> slots;
    // 返回值 = 是否真的关了一个窗口。以前恒返回 None，插件那边只能「调用成功就算关掉」，
    // 于是 close_all_containers 的计数把「本来就关着的坐标」也算进去，日志里
    // 「已关闭 N 个窗口」全是虚数，掩盖了真正没关掉的那些。
    if (!BlockDataStore::GetContainerAt(BlockPos{ x, y, z }, info, slots)) {
        Py_RETURN_FALSE;     // 该坐标上没有开着的窗口
    }
    if (info.WindowID == BlockDataStore::kWindowPlayerInventory) {
        Py_RETURN_FALSE;     // 玩家自身背包不主动关
    }
    ContainerClose cc;
    cc.WindowID      = (uint8_t)info.WindowID;
    cc.ContainerType = (uint8_t)info.WindowType;
    cc.ServerSide    = false;
    Py_BEGIN_ALLOW_THREADS
    inst->WritePacket(cc);
    LOG(LOG_VERBOSE, "[closeContainer] pos=(", x, ",", y, ",", z, ") window=", (int)cc.WindowID);
    Py_END_ALLOW_THREADS
    BlockDataStore::ForgetContainerAt(BlockPos{ x, y, z });
    Py_RETURN_TRUE;
}

// engine.closeAllContainers() —— 关掉**当前所有**已开窗（不只是插件记得的那些）。
static PyObject* close_all_containers(PyObject* self, PyObject* args) {
    (void)self; (void)args;
    std::shared_ptr<ConnectInstance> inst = get_connect_or_null();
    if (!inst) {
        SetNotReadyError();
        return NULL;
    }
    int closed = 0;
    // 同一个窗口号只能发一次 ContainerClose：① 和 ② 的数据源有重叠
    // （StoreContainerOpen 同时写 s_openInfo 与 s_seenWindows），不去重就会对
    // 同一个窗口连发两条，服务端回两条 onContainerClose，日志成对刷屏。
    std::set<uint8_t> done;

    // ① 先按 s_openInfo 精确关（有 WindowType，包内容最准确）。
    std::vector<ContainerOpenInfo> open;
    BlockDataStore::ListOpenWindows(open);
    for (const ContainerOpenInfo& info : open) {
        // 只关方块容器窗口：offhand(119)/armor(120)/hotbar(122)/ui(124) 这些伪窗口
        // 从没被"打开"过，给它们发 Close 服务端照样逐条回 onContainerClose。
        if (!BlockDataStore::IsBlockContainerWindow(info.WindowID)) continue;
        if (!done.insert((uint8_t)info.WindowID).second) continue;
        ContainerClose cc;
        cc.WindowID      = (uint8_t)info.WindowID;
        cc.ContainerType = (uint8_t)info.WindowType;
        cc.ServerSide    = false;
        Py_BEGIN_ALLOW_THREADS
        inst->WritePacket(cc);
        Py_END_ALLOW_THREADS
        BlockDataStore::RemoveWindow((uint8_t)info.WindowID);
        closed++;
    }

    // ② 再按「本会话见过的方块容器窗口」补一遍。
    const std::vector<uint8_t> seen = BlockDataStore::SeenWindows();
    for (uint8_t wid : seen) {
        if (!BlockDataStore::IsBlockContainerWindow(wid)) continue;
        if (!done.insert(wid).second) continue;   // ① 已经关过，不重复发
        ContainerClose cc;
        cc.WindowID      = wid;
        cc.ContainerType = 0;
        cc.ServerSide    = false;
        Py_BEGIN_ALLOW_THREADS
        inst->WritePacket(cc);
        Py_END_ALLOW_THREADS
        BlockDataStore::RemoveWindow(wid);
        closed++;
    }
    // 清单清空：下一轮导入重新累计，避免无限增长把每轮收尾拖成几十个包。
    BlockDataStore::ClearSeenWindows();
    if (closed > 0) {
        LOG(LOG_INFO, "[closeAllContainers] closed ", closed, " window(s)");
    }
    return PyLong_FromLong((long)closed);
}

// engine.itemStackMove(x, y, z, srcSlot, dstSlot) —— 用 ItemStackRequest(147) 的 Take
// 在同一容器内把物品搬到另一个空槽（**不改 NBT**）。
// 用途：单独验证事务链路是否真的被服务端执行（legacy 事务会被静默忽略）。
static PyObject* item_stack_move(PyObject* self, PyObject* args) {
    int x = 0;
    int y = 0;
    int z = 0;
    int srcSlot = 0;
    int dstSlot = 0;
    if (!PyArg_ParseTuple(args, "iiiii", &x, &y, &z, &srcSlot, &dstSlot)) return NULL;

    std::shared_ptr<ConnectInstance> inst = get_connect_or_null();
    if (!inst) {
        SetNotReadyError();
        return NULL;
    }
    (void)inst;   // 真正发包在 NeoContainerSlotRequest 内部重新取连接快照

    ContainerOpenInfo info{};
    std::vector<SlotItem> slots;
    if (!BlockDataStore::GetContainerAt(BlockPos{ x, y, z }, info, slots)) {
        SetApiError(ApiConnectionError, "no open container at this position, open it first");
        return NULL;
    }
    if (srcSlot < 0 || static_cast<size_t>(srcSlot) >= slots.size() ||
        dstSlot < 0 || static_cast<size_t>(dstSlot) >= slots.size() || srcSlot == dstSlot) {
        SetApiError(ApiConnectionError, "slot out of range or src == dst");
        return NULL;
    }
    SlotItem srcItem = slots[static_cast<size_t>(srcSlot)];
    if (srcItem.IsAir()) {
        SetApiError(ApiConnectionError, "source slot is empty");
        return NULL;
    }
    if (!slots[static_cast<size_t>(dstSlot)].IsAir()) {
        SetApiError(ApiConnectionError, "destination slot is not empty");
        return NULL;
    }
    if (!srcItem.HasStackID || srcItem.StackID == 0) {
        SetApiError(ApiConnectionError, "source item has no stack network id, reopen the container");
        return NULL;
    }

    // InventoryContent 下发 0 时按箱子默认的 container(7) 处理
    const uint8_t containerId = (info.HasContainerID && info.ContainerID != 0)
                              ? info.ContainerID : 7;
    const uint8_t count = static_cast<uint8_t>(srcItem.Count > 255 ? 255 : srcItem.Count);
    int32_t status = -1;
    int32_t newStackId = 0;
    int32_t respContainer = -1;
    char* err = nullptr;
    Py_BEGIN_ALLOW_THREADS
    err = NeoContainerSlotRequest(static_cast<uint8_t>(info.WindowID), containerId,
                                  static_cast<uint8_t>(srcSlot), srcItem.StackID, count, nullptr,
                                  static_cast<uint8_t>(dstSlot), 0,
                                  61, 3000, &status, &newStackId, &respContainer);
    Py_END_ALLOW_THREADS

    LOG(LOG_VERBOSE, "[itemStackMove] pos=(", x, ",", y, ",", z, ") window=", (int)info.WindowID,
        " container=", (int)containerId, " rawCid=", (int)info.ContainerID,
        " hasCid=", (int)(info.HasContainerID ? 1 : 0),
        " src=", srcSlot, " dst=", dstSlot,
        " count=", (int)count, " srcStackId=", srcItem.StackID,
        " status=", status, " newStackId=", newStackId, " respContainer=", respContainer,
        " err=", (err ? err : "none"));

    if (err) {
        SetApiError(ApiConnectionError, err);
        free(err);
        return NULL;
    }

    SlotItem moved = srcItem;
    if (newStackId != 0) {
        moved.HasStackID = true;
        moved.StackID = newStackId;
    }
    BlockDataStore::SetSlot(static_cast<uint8_t>(info.WindowID), static_cast<uint8_t>(srcSlot), SlotItem());
    BlockDataStore::SetSlot(static_cast<uint8_t>(info.WindowID), static_cast<uint8_t>(dstSlot), moved);

    PyObject* dict = PyDict_New();
    if (!dict) return NULL;
    dict_set_item(dict, "status", PyLong_FromLong(status));
    dict_set_item(dict, "container_id", PyLong_FromLong(containerId));
    dict_set_item(dict, "stack_id", PyLong_FromLong(newStackId));
    return dict;
}

// 沉包游标：上一次成功用掉的背包槽（8 = 本批还没沉过）。
//
// ★ 不能靠镜像挑格 ★ ItemStackResponse 回填与 InventorySlot 推送都靠不住：实测 8 件沉进
// 9~16 之后镜像里这 8 格仍报空，下一件又从 9 号试，连撞 8 个 status=50（一件多花 0.38s），
// 撞满上限就整批退回「8 件一波」。这里自己记账「顺序填、填过往下走」，正常路径一次命中。
// 物品搬进容器后这些格会空出来，插件搬完调 engine.resetStashCursor() 归位（不归位不出错）。
static int g_stash_cursor = 8;

// engine.resetStashCursor() -> None
// 背包槽 9~35 已经腾空（搬进容器了）时归位沉包游标。
static PyObject* reset_stash_cursor(PyObject* self, PyObject* args) {
    (void)self;
    (void)args;
    g_stash_cursor = 8;
    Py_RETURN_NONE;
}

// engine.stashHotbar(slot, stackId, count[, dstSlot]) -> {status, slot, stack_id}
// 把快捷栏的一件物品挪进背包格（container 12 的槽 9~35），腾出快捷栏。
// 起因：give/enchant 只能用快捷栏 9 格（第 1 格留给铁砧暂存），不沉包就只能 8 件一批；
// 沉包后附魔完立刻腾位继续 give，整批只开一次容器窗口。
// 沉进背包后仍可改名（RenameItemWithAnvilEx 支持 0~35）和搬运（itemTransfer 同）。
// ⚠ 这是 12→12 同容器移动，历史上被服务端判 status=49；必须按 status 处理，
//   失败退回「8 件一批」，不能假设一定成功。
static PyObject* stash_hotbar(PyObject* self, PyObject* args) {
    (void)self;
    int slot = 0;
    int stackId = 0;
    int count = 0;
    int dstSlot = -1;
    if (!PyArg_ParseTuple(args, "iii|i", &slot, &stackId, &count, &dstSlot)) return NULL;
    if (slot < 0 || slot > 8) {
        SetApiError(ApiConnectionError, "hotbar slot must be 0 ~ 8");
        return NULL;
    }
    if (count < 1 || count > 255 || stackId == 0) {
        SetApiError(ApiConnectionError, "count/stack id out of range");
        return NULL;
    }
    if (!get_connect_or_null()) {
        SetNotReadyError();
        return NULL;
    }

    // ★ 候选目标格：从沉包游标往后顺序排，试过的槽只失败一次 ★
    // 顺序 = 游标之后（上次沉到哪，这次接着往下填）→ 9 号起补一遍（前面可能已腾空）。
    std::vector<int> cands;
    auto pushCand = [&cands](int s) {
        if (s < 9 || s > 35) return;
        for (size_t i = 0; i < cands.size(); ++i) {
            if (cands[i] == s) return;
        }
        cands.push_back(s);
    };
    if (dstSlot >= 9 && dstSlot <= 35) {
        pushCand(dstSlot);
        for (int s = dstSlot + 1; s <= 35; ++s) pushCand(s);
        for (int s = 9; s < dstSlot; ++s) pushCand(s);
    } else {
        for (int s = g_stash_cursor + 1; s <= 35; ++s) pushCand(s);
        for (int s = 9; s <= g_stash_cursor; ++s) pushCand(s);
    }
    if (cands.empty()) {
        SetApiError(ApiConnectionError, "no free inventory slot");
        return NULL;
    }

    int32_t status = -1;
    int32_t dstStackOut = 0;
    int32_t srcStackOut = 0;
    int dst = -1;
    char* err = nullptr;
    const size_t kMaxTries = 12;      // 每次一次往返，上限只防「背包全满」时空转
    const size_t tries = cands.size() < kMaxTries ? cands.size() : kMaxTries;
    for (size_t i = 0; i < tries; ++i) {
        dst = cands[i];
        status = -1;
        dstStackOut = 0;
        srcStackOut = 0;
        Py_BEGIN_ALLOW_THREADS
        err = NeoItemStackTransfer(12, static_cast<uint8_t>(slot),
                                   stackId,
                                   12, static_cast<uint8_t>(dst),
                                   0, static_cast<uint8_t>(count), nullptr,
                                   61, 3000, &status, &dstStackOut, &srcStackOut);
        Py_END_ALLOW_THREADS
        LOG(status == 0 && !err ? LOG_VERBOSE : LOG_INFO, "[stashHotbar] src=12/", slot,
            " stack=", stackId, " count=", count,
            " dst=12/", dst, " try=", (int)(i + 1), "/", (int)tries,
            " status=", status, " outDstStack=", dstStackOut,
            " outSrcStack=", srcStackOut, " err=", (err ? err : "none"));
        if (err) break;
        if (status == 0) {
            g_stash_cursor = dst;         // 记住填到哪，下一件直接从后面接着填
            break;
        }
        if (status != 50) break;          // 不是「目标槽占用」，换格没意义
    }
    if (err) {
        SetApiError(ApiConnectionError, err);
        free(err);
        return NULL;
    }
    PyObject* dict = PyDict_New();
    if (!dict) return NULL;
    dict_set_item(dict, "status", PyLong_FromLong(status));
    dict_set_item(dict, "slot", PyLong_FromLong(dst));
    dict_set_item(dict, "stack_id", PyLong_FromLong(dstStackOut));
    dict_set_item(dict, "src_slot", PyLong_FromLong(slot));
    dict_set_item(dict, "src_stack_id", PyLong_FromLong(srcStackOut));
    return dict;
}

// engine.renameStash(slot, stackId, count, name, ax, ay, az) -> {status, slot, stack_id, error?}
//
// 「铁砧改名」和「沉包」本来是同一次移动的两半：改完名物品必须离开快捷栏，
// 而腾挪只能在铁砧窗口开着时做。合成一次往返（NeoRenameStashAnvil）之后，
// 27 件就能省掉 26 次 12→12 的 Take（实测 ~60ms/件）。
//
// 目标格仍按沉包游标顺序挑（镜像对刚沉进去的格子恒报空，不能靠镜像选格），
// 只有 status==50（目标槽占用）才换下一格，其余状态立刻收手。
static PyObject* rename_stash(PyObject* self, PyObject* args) {
    (void)self;
    int slot = 0, stackId = 0, count = 0;
    const char* name = nullptr;
    int ax = 0, ay = 0, az = 0;
    if (!PyArg_ParseTuple(args, "iiisiii", &slot, &stackId, &count, &name,
                          &ax, &ay, &az)) {
        return NULL;
    }
    if (slot < 0 || slot > 8) {
        SetApiError(ApiConnectionError, "hotbar slot must be 0 ~ 8");
        return NULL;
    }
    if (count < 1 || count > 255 || stackId == 0) {
        SetApiError(ApiConnectionError, "count/stack id out of range");
        return NULL;
    }
    if (!name || name[0] == '\0') {
        SetApiError(ApiConnectionError, "rename name is empty");
        return NULL;
    }
    if (!get_connect_or_null()) {
        SetNotReadyError();
        return NULL;
    }

    // ★ 只试一个目标格 ★
    // 一次重试就是一整个「改名+沉包」双请求往返（实测 ~60ms），而且 status=50 说明
    // 背包记账和真实布局脱节了 —— 与其盲试 3 格，不如立刻退回「Ex2 + stashHotbar」，
    // 那条路自己会挑格。游标填满 35 就回卷到 9 再试一次。
    const int first = (g_stash_cursor + 1 > 35) ? 9 : g_stash_cursor + 1;
    int32_t status = -1;
    int32_t dstSid = 0;
    int32_t srcSid = 0;
    char* err = nullptr;
    Py_BEGIN_ALLOW_THREADS
    err = NeoRenameStashAnvil(ax, ay, az, slot, stackId, (uint8_t)count, name,
                              first, 3000, &status, &dstSid, &srcSid);
    Py_END_ALLOW_THREADS
    LOG(status == 0 && !err ? LOG_VERBOSE : LOG_INFO, "[renameStashPy] src=12/", slot,
        " stack=", stackId, " count=", count, " dst=12/", first,
        " status=", status, " sid=", dstSid, "/", srcSid,
        " err=", (err ? err : "none"));
    if (err) {
        SetApiError(ApiConnectionError, err);
        free(err);
        return NULL;
    }
    if (status == 0) g_stash_cursor = first;
    PyObject* dict = PyDict_New();
    if (!dict) return NULL;
    dict_set_item(dict, "status", PyLong_FromLong(status));
    dict_set_item(dict, "slot", PyLong_FromLong(first));
    dict_set_item(dict, "stack_id", PyLong_FromLong(dstSid));
    dict_set_item(dict, "src_stack_id", PyLong_FromLong(srcSid));
    // renamed = 改名那一跳过了（沉包那一跳可能失败，此时物品仍在原快捷栏格）
    dict_set_item(dict, "renamed", PyLong_FromLong(srcSid != 0 ? 1 : 0));
    return dict;
}

// engine.itemTransfer(srcContainer, srcSlot, srcStackId,
// ⚠ 只有「合成类界面」（铁砧/工作台/附魔台…）打开时才被服务端允许；
static PyObject* item_transfer(PyObject* self, PyObject* args) {
    int srcContainer = 0;
    int srcSlot = 0;
    int srcStackId = 0;
    int dstContainer = 0;
    int dstSlot = 0;
    int dstStackId = 0;
    int count = 0;
    int newNetId = 0;
    int newCount = 0;
    int newMetadata = 0;
    int newBlockRuntimeId = 0;
    int craftOut = 61;
    int timeoutMs = 3000;
    Py_buffer extraBuf;
    extraBuf.obj = NULL;
    if (!PyArg_ParseTuple(args, "iiiiiii|iiiiy*ii",
                          &srcContainer, &srcSlot, &srcStackId,
                          &dstContainer, &dstSlot, &dstStackId, &count,
                          &newNetId, &newCount, &newMetadata, &newBlockRuntimeId,
                          &extraBuf, &craftOut, &timeoutMs)) {
        return NULL;
    }
    if (srcContainer < 0 || srcContainer > 255 || dstContainer < 0 || dstContainer > 255 ||
        srcSlot < 0 || srcSlot > 255 || dstSlot < 0 || dstSlot > 255 ||
        count < 1 || count > 255) {
        if (extraBuf.obj) PyBuffer_Release(&extraBuf);
        SetApiError(ApiConnectionError, "container/slot/count out of range");
        return NULL;
    }

    std::shared_ptr<ConnectInstance> inst = get_connect_or_null();
    if (!inst) {
        if (extraBuf.obj) PyBuffer_Release(&extraBuf);
        SetNotReadyError();
        return NULL;
    }
    (void)inst;   // 真正发包在 NeoItemStackTransfer 内部重新取连接快照

    // newNetId != 0 表示「上报自定义结果物品」
    SlotItem newItem;
    const void* newItemPtr = nullptr;
    if (newNetId != 0) {
        newItem.NetworkID = newNetId;
        newItem.Count = static_cast<uint16_t>(newCount);
        newItem.Metadata = static_cast<uint32_t>(newMetadata);
        newItem.BlockRuntimeID = newBlockRuntimeId;
        if (extraBuf.obj && extraBuf.len > 0) {
            const uint8_t* data = static_cast<const uint8_t*>(extraBuf.buf);
            newItem.Extra.assign(data, data + extraBuf.len);
        }
        // 新造堆栈不能沿用旧 stack network id
        newItem.HasStackID = false;
        newItem.StackID = 0;
        newItemPtr = &newItem;
    }
    const size_t newExtraLen = newItem.Extra.size();
    if (extraBuf.obj) PyBuffer_Release(&extraBuf);

    int32_t status = -1;
    int32_t dstStackIdOut = 0;
    int32_t srcStackIdOut = 0;
    char* err = nullptr;
    Py_BEGIN_ALLOW_THREADS
    err = NeoItemStackTransfer(static_cast<uint8_t>(srcContainer), static_cast<uint8_t>(srcSlot),
                               srcStackId,
                               static_cast<uint8_t>(dstContainer), static_cast<uint8_t>(dstSlot),
                               dstStackId, static_cast<uint8_t>(count), newItemPtr,
                               craftOut, timeoutMs, &status, &dstStackIdOut, &srcStackIdOut);
    Py_END_ALLOW_THREADS

    LOG(status == 0 && !err ? LOG_VERBOSE : LOG_INFO, "[itemTransfer] src=", srcContainer,
        "/", srcSlot, " stack=", srcStackId,
        " dst=", dstContainer, "/", dstSlot, " dstStack=", dstStackId,
        " count=", count, " craft=", (newItemPtr ? 1 : 0),
        " craftOut=", craftOut, " netid=", newNetId, " newExtra=", (int)newExtraLen,
        " status=", status, " outDstStack=", dstStackIdOut, " outSrcStack=", srcStackIdOut,
        " err=", (err ? err : "none"));

    if (err) {
        SetApiError(ApiConnectionError, err);
        free(err);
        return NULL;
    }

    PyObject* dict = PyDict_New();
    if (!dict) return NULL;
    dict_set_item(dict, "status", PyLong_FromLong(status));
    dict_set_item(dict, "src_container", PyLong_FromLong(srcContainer));
    dict_set_item(dict, "src_slot", PyLong_FromLong(srcSlot));
    dict_set_item(dict, "dst_container", PyLong_FromLong(dstContainer));
    dict_set_item(dict, "dst_slot", PyLong_FromLong(dstSlot));
    dict_set_item(dict, "src_stack_id", PyLong_FromLong(srcStackIdOut));
    dict_set_item(dict, "dst_stack_id", PyLong_FromLong(dstStackIdOut));
    return dict;
}

// engine.transferBatch(srcContainer, dstContainer, moves[, timeout_ms])
//   moves = [(srcSlot, srcStackId, dstSlot, dstStackId, count), ...]
// 一个 ItemStackRequest(147) 包把 N 条 Take 一次发完、一次等齐。
// 逐条结果：{"status", "src_slot", "src_stack_id", "dst_slot", "dst_stack_id"}。
// 为什么要它：单条往返实测 ≈90ms，27 件逐个搬 = 2.5s，而这些请求互不依赖。
static PyObject* transfer_batch(PyObject* self, PyObject* args) {
    (void)self;
    int srcContainer = 0;
    int dstContainer = 0;
    int timeoutMs = 3000;
    PyObject* movesObj = nullptr;
    if (!PyArg_ParseTuple(args, "iiO|i", &srcContainer, &dstContainer, &movesObj, &timeoutMs)) {
        return NULL;
    }
    if (srcContainer < 0 || srcContainer > 255 || dstContainer < 0 || dstContainer > 255 ||
        timeoutMs < 100) {
        SetApiError(ApiConnectionError, "container/timeout out of range");
        return NULL;
    }
    PyObject* seq = PySequence_Fast(movesObj, "moves must be a sequence of 5-tuples");
    if (!seq) return NULL;
    const Py_ssize_t n = PySequence_Fast_GET_SIZE(seq);
    if (n <= 0 || n > 128) {
        Py_DECREF(seq);
        SetApiError(ApiConnectionError, "batch size out of range (1..128)");
        return NULL;
    }
    std::vector<int32_t> srcSlots((size_t)n), srcSids((size_t)n),
                          dstSlots((size_t)n), dstSids((size_t)n), counts((size_t)n);
    for (Py_ssize_t i = 0; i < n; ++i) {
        PyObject* it = PySequence_Fast_GET_ITEM(seq, i);
        int a = 0, b = 0, c = 0, d = 0, e = 0;
        if (!PyArg_ParseTuple(it, "iiiii", &a, &b, &c, &d, &e)) {
            Py_DECREF(seq);
            return NULL;
        }
        if (a < 0 || a > 255 || c < 0 || c > 255 || e < 1 || e > 255) {
            Py_DECREF(seq);
            SetApiError(ApiConnectionError, "slot/count out of range in batch");
            return NULL;
        }
        srcSlots[(size_t)i] = a; srcSids[(size_t)i] = b;
        dstSlots[(size_t)i] = c; dstSids[(size_t)i] = d; counts[(size_t)i] = e;
    }
    Py_DECREF(seq);

    std::vector<int32_t> st((size_t)n, -1), dstOut((size_t)n, 0), srcOut((size_t)n, 0);
    char* err = nullptr;
    Py_BEGIN_ALLOW_THREADS
    err = NeoItemStackTransferBatch(static_cast<uint8_t>(srcContainer),
                                    static_cast<uint8_t>(dstContainer),
                                    srcSlots.data(), srcSids.data(),
                                    dstSlots.data(), dstSids.data(), counts.data(),
                                    static_cast<int32_t>(n), timeoutMs,
                                    st.data(), dstOut.data(), srcOut.data());
    Py_END_ALLOW_THREADS
    if (err) {
        SetApiError(ApiConnectionError, err);
        free(err);
        return NULL;
    }

    PyObject* list = PyList_New(n);
    if (!list) return NULL;
    for (Py_ssize_t i = 0; i < n; ++i) {
        PyObject* d = PyDict_New();
        if (!d) { Py_DECREF(list); return NULL; }
        dict_set_item(d, "status", PyLong_FromLong(st[(size_t)i]));
        dict_set_item(d, "src_slot", PyLong_FromLong(srcSlots[(size_t)i]));
        dict_set_item(d, "src_stack_id", PyLong_FromLong(srcOut[(size_t)i]));
        dict_set_item(d, "dst_slot", PyLong_FromLong(dstSlots[(size_t)i]));
        dict_set_item(d, "dst_stack_id", PyLong_FromLong(dstOut[(size_t)i]));
        PyList_SET_ITEM(list, i, d);
    }
    return list;
}

// engine.setVerboseLog(on) — 开关「逐件细节日志」。
// 默认关闭：改名/搬运/沉包每条链路一件十几行（send req/act、resp、after-txn…），
// 27 件就是几百行，纯文本 IO 全在关键路径上。排障时打开即可看到全部细节；
// 每条链路仍然保留一行 INFO 摘要（[renameBatch] / [transferBatch] / 失败行）。
static PyObject* set_verbose_log(PyObject* self, PyObject* args) {
    (void)self;
    int on = 0;
    if (!PyArg_ParseTuple(args, "p", &on)) return NULL;
    Logger::getInstance().setVerbose(on != 0);
    Py_RETURN_NONE;
}

// engine.enchantViaScreen(inputContainer, inputSlot, invSlot, invStackId, count,
// 在一个 ItemStackRequest(147) 包里发 3 条独立请求（铁砧/工作台界面必须已打开），
static PyObject* enchant_via_screen(PyObject* self, PyObject* args) {
    int inputContainer = 0;
    int inputSlot = 0;
    int invSlot = 0;
    int invStackId = 0;
    int count = 0;
    int newNetId = 0;
    int newCount = 0;
    int newMetadata = 0;
    int newBlockRuntimeId = 0;
    int craftOut = 61;
    int timeoutMs = 3000;
    Py_buffer extraBuf;
    extraBuf.obj = NULL;
    if (!PyArg_ParseTuple(args, "iiiii|iiiiy*ii",
                          &inputContainer, &inputSlot, &invSlot, &invStackId, &count,
                          &newNetId, &newCount, &newMetadata, &newBlockRuntimeId,
                          &extraBuf, &craftOut, &timeoutMs)) {
        return NULL;
    }
    if (inputContainer < 0 || inputContainer > 255 || inputSlot < 0 || inputSlot > 255 ||
        invSlot < 0 || invSlot > 255 || count < 1 || count > 255 || newNetId == 0) {
        if (extraBuf.obj) PyBuffer_Release(&extraBuf);
        SetApiError(ApiConnectionError, "invalid arguments");
        return NULL;
    }

    SlotItem newItem;
    newItem.NetworkID = newNetId;
    newItem.Count = static_cast<uint16_t>(newCount);
    newItem.Metadata = static_cast<uint32_t>(newMetadata);
    newItem.BlockRuntimeID = newBlockRuntimeId;
    if (extraBuf.obj && extraBuf.len > 0) {
        const uint8_t* data = static_cast<const uint8_t*>(extraBuf.buf);
        newItem.Extra.assign(data, data + extraBuf.len);
    }
    newItem.HasStackID = false;
    newItem.StackID = 0;
    const size_t extraLen = newItem.Extra.size();
    if (extraBuf.obj) PyBuffer_Release(&extraBuf);

    int32_t status = -1;
    int32_t invStackOut = 0;
    char* err = nullptr;
    Py_BEGIN_ALLOW_THREADS
    err = NeoEnchantViaScreen(static_cast<uint8_t>(inputContainer), static_cast<uint8_t>(inputSlot),
                              static_cast<uint8_t>(invSlot), invStackId, static_cast<uint8_t>(count),
                              &newItem, craftOut, timeoutMs, &status, &invStackOut);
    Py_END_ALLOW_THREADS

    LOG(LOG_INFO, "[enchantViaScreen] input=", inputContainer, "/", inputSlot,
        " inv=", invSlot, " invStack=", invStackId, " count=", count,
        " craftOut=", craftOut, " netid=", newNetId, " newExtra=", (int)extraLen,
        " status=", status, " outInvStack=", invStackOut, " err=", (err ? err : "none"));

    if (err) {
        SetApiError(ApiConnectionError, err);
        free(err);
        return NULL;
    }

    PyObject* dict = PyDict_New();
    if (!dict) return NULL;
    dict_set_item(dict, "status", PyLong_FromLong(status));
    dict_set_item(dict, "inv_slot", PyLong_FromLong(invSlot));
    dict_set_item(dict, "stack_id", PyLong_FromLong(invStackOut));
    return dict;
}

// ---------------- 手持物品广播同步 ----------------
// 服务端回执（PlayerHotBar 48 入站）：服务端**真实**选中的快捷栏槽。
// setHeldItem 发包后等序号变化，确认服务端已处理这次切槽再继续。
static std::atomic<int> s_serverSlot{-1};
static std::atomic<long long> s_serverSlotSeq{0};
// 服务端确认生效、且当时手上确实是空气的快捷栏槽（-1 = 没有）。
// 只给 NeoLib 开铁砧点击当第一候选用：必须是真空手，不能是物品槽。
static std::atomic<int> s_confirmedEmptySlot{-1};
// 「本服到底回不回 PlayerHotBar(48)」的自适应判定。
// 依据：本服一次会话发 166 条 48，但绝大多数是它自己的周期性重同步（报的是「它认为的槽」），
// 不是对我们 MobEquipment 的回答 ⇒ 判据只能是「回声值 == 请求槽」。
// 从未确认（等满窗口）连续 kEchoDeadMissNeed 次即压窗口到 kEchoDeadWaitMs；确认到手即撤销（自愈）。
static std::atomic<int>  s_hotbarEchoMiss{0};
static std::atomic<int>  s_hotbarEchoDead{0};        // 1 = 已判定本服的 48 不能确认切槽
static constexpr int     kEchoDeadWaitMs = 30;
// 连续多少次「等满窗口仍未被确认」才判定。一轮导入通常只有 6~10 次切槽
// （每波一次传送带 + 每次开箱前切空手），取 3 既能让第一波就生效，又不会
// 把「服务端只是偶尔慢一次」当成失效。
static constexpr int     kEchoDeadMissNeed = 2;

static long long SteadyMs() {
    // 收敛：原来这里自己读 steady_clock 再 cast 成 long long，与 Core/TimeUtils.h 的
    // timeutil::NowMs() 是同一件事的两份实现。留这个薄壳只为不改几十处调用点。
    return static_cast<long long>(timeutil::NowMs());
}

// 由 CallbackManager::onPlayerHotBar 在收包线程调用：只写原子量，不碰 GIL。
// ★ 这里**不再**清零 s_hotbarEchoMiss / s_hotbarEchoDead ★
// 抓包实证（server_packets.log，一次会话 7964 个入站包）：本服**会**发 48，而且一发
// 166 条 —— 但绝大多数是它自己的周期性背包/手持重同步，报的是「它当前认为的槽」，
// 不是对我们这次 MobEquipment 的回答。原实现一收到 48 就当「本服会回声」清零计数，
// 于是自适应判定在真实节奏下永远立不住（166 次重置 vs 一轮导入不到 10 次切槽），
// setHeldItem 每次照付满窗（120~220ms）。计数与判定改由调用方按「本次是否真被
// 确认（回声值 == 目标槽）」来记 —— 见 set_held_item 尾部。
void EngineOnServerHotBar(int slot, bool selectSlot) {
    (void)selectSlot;
    if (slot < 0 || slot > 8) return;
    s_serverSlot.store(slot, std::memory_order_release);
    s_serverSlotSeq.fetch_add(1, std::memory_order_release);
}

// ---------------- Event(65) 底层解析 ----------------
// 线格式（去掉抓包头 5 字节 fb ff ff ff 9f 后的真实包体）：
//   05 16 01 08 <flag> 00 <len> <eventName> [2a <len> <errorCode>]
//   flag: 02 = 成功，00 = 失败；失败时后随 '*' + errorCode（如 commands.tickingarea...）。
// 抓包实证（server_packets.log）：
//   +4579ms  05 16 01 08 02 00 04 "list" 00
//   +11078ms 05 16 01 08 02 00 0b "tickingarea" 00        ← 金丝雀 add 的成功回执
// 成功的 tickingarea 事件**不带区域名**，所以只能按条数对账，不能按名字归因。
// 解析放在 C++：Python 只读计数，不再自己扫字节（原实现按 args[0] 取 bytes 下标，
// 拿到整数后 isinstance 直接失败，seen 恒为 0，金丝雀永远判不出）。
static std::atomic<long long> s_ev65Seen{0};       // 收到的 Event(65) 总条数
static std::atomic<long long> s_ev65TickOk{0};     // tickingarea 成功条数
static std::atomic<long long> s_ev65TickFail{0};   // tickingarea 失败条数
static std::atomic<long long> s_ev65OtherFail{0};  // 其它事件失败条数
static std::mutex s_ev65ErrMutex;
static std::string s_ev65LastErr;                  // 最近一次错误码（仅失败时更新）

// 在包体里找第一段以 prefix 开头的可打印 ASCII，返回起始下标；找不到返回 npos。
static size_t FindPrintableRun(const uint8_t* data, size_t n, const char* prefix) {
    const size_t plen = std::strlen(prefix);
    if (n < plen) return std::string::npos;
    for (size_t i = 0; i + plen <= n; ++i) {
        if (std::memcmp(data + i, prefix, plen) != 0) continue;
        // 前一个字节若是字母/数字/下划线，说明命中的是更长标识符的中段
        // （如 "subtickingarea"）。注意失败回执里错误码前面是 '*'（可打印），
        // 所以这里只排除标识符字符，不能按「是否可打印」判。
        if (i > 0) {
            const uint8_t p = data[i - 1];
            const bool ident = (p >= '0' && p <= '9') || (p >= 'A' && p <= 'Z') ||
                               (p >= 'a' && p <= 'z') || p == '_';
            if (ident) continue;
        }
        return i;
    }
    return std::string::npos;
}

// 由 CallbackManager::onEvent 在收包线程调用：只写原子量/短锁，不碰 GIL。
void EngineOnEventPacket(const uint8_t* data, size_t n) {
    if (!data || n == 0) return;
    s_ev65Seen.fetch_add(1, std::memory_order_relaxed);

    // 失败判定：包体里出现 "commands." 开头的错误码即为失败。
    const size_t c = FindPrintableRun(data, n, "commands.");
    std::string err;
    if (c != std::string::npos) {
        size_t e = c;
        while (e < n && data[e] >= 32 && data[e] < 127) ++e;
        err.assign(reinterpret_cast<const char*>(data + c), e - c);
    }

    // 事件名：只关心 tickingarea；其它事件（list/gamerule/...）不计入 add 口径。
    if (FindPrintableRun(data, n, "tickingarea") == std::string::npos) {
        if (!err.empty()) s_ev65OtherFail.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (err.empty()) {
        s_ev65TickOk.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    s_ev65TickFail.fetch_add(1, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lock(s_ev65ErrMutex);
        s_ev65LastErr = err;
    }
}

// engine.ev65_counts() -> (seen, tick_ok, tick_fail, other_fail, last_err)
static PyObject* ev65_counts(PyObject* self, PyObject* args) {
    (void)self;
    (void)args;
    std::string lastErr;
    {
        std::lock_guard<std::mutex> lock(s_ev65ErrMutex);
        lastErr = s_ev65LastErr;
    }
    PyObject* dict = PyDict_New();
    if (!dict) return NULL;
    dict_set_item(dict, "seen", PyLong_FromLongLong(s_ev65Seen.load(std::memory_order_acquire)));
    dict_set_item(dict, "ok", PyLong_FromLongLong(s_ev65TickOk.load(std::memory_order_acquire)));
    dict_set_item(dict, "add_fail", PyLong_FromLongLong(s_ev65TickFail.load(std::memory_order_acquire)));
    dict_set_item(dict, "other_fail", PyLong_FromLongLong(s_ev65OtherFail.load(std::memory_order_acquire)));
    dict_set_item(dict, "last_err", PyTextFromUtf8(lastErr.c_str()));
    return dict;
}

// 供 NeoLib 开铁砧点击使用：Python 侧最近一次**服务端确认生效的空手槽**。
// 开砧点击必须用空手槽，而 C++ 自己的背包镜像常常滞后（刚 replaceitem 落槽的
// 物品还没推下来），会把「镜像里是空气、实际有物品」的槽当成空手去点，
// 服务端一律拒绝，白白多等 300ms×N。Python 侧切空手时已拿到 48 回执，
// 这里把那个槽直接交给点击链当第一候选。返回 -1 = 没有可用的确认空手槽。
int EngineConfirmedSelectedSlot() {
    return s_confirmedEmptySlot.load(std::memory_order_acquire);
}

// 供 NeoLib 开铁砧点击使用：服务端**当前真实选中槽**（PlayerHotBar 回包写入）。
// 点击包里必须同时携带「该槽的真实物品」与「服务端当前选中的槽」，
// 服务端才会把这次点击当成玩家自己右键开铁砧；返回 -1 = 尚未确认。
int EngineServerSelectedSlot() {
    return s_serverSlot.load(std::memory_order_acquire);
}

static bool SameHeldItem(const SlotItem& a, const SlotItem& b) {
    if (a.IsAir() || b.IsAir()) return a.IsAir() && b.IsAir();
    return a.NetworkID == b.NetworkID && a.Count == b.Count &&
           a.Metadata == b.Metadata && a.BlockRuntimeID == b.BlockRuntimeID &&
           a.HasStackID == b.HasStackID && a.StackID == b.StackID &&
           a.Extra == b.Extra;
}

// 用一次 click_air 事务把「机器人手里真正拿着的东西」推给服务端。
// 对照 flowers-for-machines（全仓 0 处构造 MobEquipment）：它只靠携带 held_item 的
// InventoryTransaction 驱动服务端更新装备并广播给别人（BotClick.ClickAir）。
// 我们自己拼的 MobEquipment 用的是本地镜像，镜像滞后时等于把错误手持塞给服务端，
// 别人反而看不到手上的东西。
// withSettle=false 供收包线程调用方使用：那条路径绝不 sleep。
static void SendHeldBroadcast(std::shared_ptr<ConnectInstance>& inst, ClientInstance* ci,
                              uint8_t slot, const SlotItem& item, bool withSettle) {
    if (!inst) return;
    // ★ 每次都发 PlayerHotBar ★
    // 曾经用「本地账本相同就跳过」省包，结果是账本与服务端真实选中槽
    // 会漂移（openContainer 里也会发 PlayerHotBar 却不更新账本），一旦账本
    // 比服务端超前，切槽包就被跳过，紧接着的 /enchant 落到上一件上（实测：
    // 鞘翅的附魔打到同箱的剑上）。切槽是服务端状态的唯一同步手段，不能省。
    // 仍然只发一次：这是「每次切槽发一次」，不是「同一次切槽发两遍」。
    PlayerHotBar hb;
    hb.SelectedSlot = slot;
    hb.WindowID     = 0;
    hb.SelectSlot   = true;
    inst->WritePacket(hb);

    // 装备可见性只能靠 MobEquipment(31)：PlayerHotBar 只改「选中槽」，不会让别人的
    // 客户端更新手里的东西。抓包实证：整轮 tx id=48 有发、tx id=31 恒为 0 —— 服务端
    // 从未收到过装备变更，别人自然一直看旧画面。click_air 管「用物品」，
    // MobEquipment 管「看到什么」，两条同时发，互不替代。
    uint64_t heldRuntimeID = 0;
    if (ci && ci->getLocalPlayer()) {
        heldRuntimeID = ci->getLocalPlayer()->GetSnapshot().entityRuntimeID;
    }
    if (heldRuntimeID != 0) {
        MobEquipment eq;
        eq.EntityRuntimeID = heldRuntimeID;
        eq.Item            = item;
        eq.Slot            = slot;
        eq.SelectedSlot    = slot;
        eq.WindowID        = 0;
        // 同上：只发一次，不再双发赌成功率。
        inst->WritePacket(eq);
    }

    // 不发 click_air：那是「使用物品」，服务端会真的把手里的东西用掉。
    // 抓包实证：自动路径每轮发一次，6.4 秒后背包 36 格全空 —— 手持自然变成空气。
    if (ci) ci->updateLocalPlayerStateOnServer();
    if (withSettle) {
        std::this_thread::sleep_for(std::chrono::milliseconds(kAuthGapMs));
        if (ci) ci->updateLocalPlayerStateOnServer();
    }
}

// 背包镜像变化后调用：把「机器人手持」按镜像重新广播（无变化时不发包）。
// 供 CallbackManager.cpp / NeoLib.cpp 通过前置声明直接调用。
void EngineResyncHeldItem() {
    int slot = -1;
    {
        std::lock_guard<std::mutex> lock(s_heldMutex);
        slot = s_heldSlot;
    }
    if (slot < 0 || slot > 8) return;          // 从未广播过手持：不主动打扰
    std::shared_ptr<ConnectInstance> inst = get_connect_or_null();
    if (!inst) return;
    ClientInstance* ci = g_client_instance;
    if (!ci || !ci->getLocalPlayer()) return;
    const uint64_t runtimeID = ci->getLocalPlayer()->GetSnapshot().entityRuntimeID;
    if (runtimeID == 0) return;

    SlotItem item{};
    BlockDataStore::GetSlot(0, (uint8_t)slot, item);   // 单格取，不整份拷背包
    // 空气但带 stack id = 服务端有物品、镜像还没拿到物品身份（ItemStackResponse
    // 不回物品本体）。这时拿不到正确的网络物品 id，发 air 会让别人看到空手，
    // 比「保持旧画面」更糟 —— 留给显式 .手持 处理。
    if (item.IsIdentityUnknown()) {
        LOG(LOG_VERBOSE, "[held] slot ", slot, " is air with stack id ", item.StackID,
            " -> skip rebroadcast (identity unknown)");
        return;
    }
    {
        std::lock_guard<std::mutex> lock(s_heldMutex);
        // ★ 槽位也参与判定 ★
        // 只比物品是不够的：同一次切槽后镜像回包会再触发一轮 resync，
        // 镜像里的 Extra（NBT 序列化串）与调用方传入的对象未必逐字节相同，
        // 于是被当成「有变化」重发一遍 —— 抓包里每次切槽都能看到同一个槽
        // 发两条 PlayerHotBar（如 24900/25025 都是 slot 1）。
        // 只要槽没变、物品身份（netid/count/stackid）一致，就无需重发。
        const bool sameSlot = (s_heldSlot == slot);
        const bool sameIdentity =
            item.NetworkID == s_heldItem.NetworkID &&
            item.Count == s_heldItem.Count &&
            item.HasStackID == s_heldItem.HasStackID &&
            item.StackID == s_heldItem.StackID &&
            item.Metadata == s_heldItem.Metadata &&
            item.BlockRuntimeID == s_heldItem.BlockRuntimeID &&
            item.IsAir() == s_heldItem.IsAir();
        if (sameSlot && sameIdentity) return;   // 没变化：不重复发包
        s_heldSlot = slot;
        s_heldItem = item;
    }

    // 收包线程调用：不带 settle，绝不 sleep。
    SendHeldBroadcast(inst, ci, static_cast<uint8_t>(slot), item, false);
    LOG(LOG_VERBOSE, "[held] inventory changed -> rebroadcast slot=", slot,
        " netid=", item.NetworkID, " count=", (int)item.Count,
        " air=", (int)(item.IsAir() ? 1 : 0));
}

// 只发 MobEquipment：click_air 是「用物品」，不能每个 tick 发（会吃掉/放下东西）。
static void SendMobEquipmentOnly(std::shared_ptr<ConnectInstance>& inst, ClientInstance* ci,
                                 uint8_t slot, const SlotItem& item) {
    if (!inst || !ci || !ci->getLocalPlayer()) return;
    const uint64_t runtimeID = ci->getLocalPlayer()->GetSnapshot().entityRuntimeID;
    if (runtimeID == 0) return;
    MobEquipment eq;
    eq.EntityRuntimeID = runtimeID;
    eq.Item            = item;
    eq.Slot            = slot;
    eq.SelectedSlot    = slot;
    eq.WindowID        = 0;
    inst->WritePacket(eq);
}

// 由 ClientInstance::BaseTick 每 tick 调用（tick 线程，无 GIL、不 sleep）：
// 手持变化立刻补一条 MobEquipment，没变化也每 20 tick（1s）刷一次，
// 这样即使没人调用 setHeldItem/broadcastHeld，别人也一直看得到手里的东西。
void EngineHeldTick() {
    std::shared_ptr<ConnectInstance> inst = get_connect_or_null();
    if (!inst) return;
    ClientInstance* ci = g_client_instance;
    if (!ci || !ci->getLocalPlayer()) return;
    if (ci->getLocalPlayer()->GetSnapshot().entityRuntimeID == 0) return;

    int slot = 0;
    { std::lock_guard<std::mutex> lock(s_heldMutex); slot = s_heldSlot; }
    if (slot < 0 || slot > 8) slot = 0;

    SlotItem item{};
    if (!BlockDataStore::GetSlot(0, static_cast<uint8_t>(slot), item)) return;

    // ★ 本 tick 只刷新「可见性」，绝不改选中槽 ★
    // 旧写法在这里「手持槽是空气就自动找第一个非空槽、并补发 PlayerHotBar」。
    // 锻造链是显式 setHeldItem 逐件切槽的，tick 线程这么一抢，就会出现：
    // Python 刚把选中槽切到 2（鞘翅），下一个 tick 读到 s_heldSlot 还是旧的 0
    // （剑），于是补发 PlayerHotBar(0) 把选中槽抢回去 —— 紧接着的 /enchant 26
    // 就落到了槽 0 的剑上（实测「期望 [9] 实得 [9,26]」、鞘翅却 []）。
    // 选中槽只能由显式 setHeldItem / SendHeldBroadcast 决定，tick 不得竞争。
    if (item.IsIdentityUnknown()) return;

    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(s_heldMutex);
        if (!SameHeldItem(item, s_heldItem)) { s_heldItem = item; changed = true; }
    }
    if (!changed) return;
    SendMobEquipmentOnly(inst, ci, static_cast<uint8_t>(slot), item);
}

// engine.setHeldItem(slot) —— 让机器人**真正手持**快捷栏第 slot 格，并广播给其他玩家。
// item 必须与服务端记录一致：全部字段取自 InventoryContent 镜像，extra 原样回写。
static PyObject* set_held_item(PyObject* self, PyObject* args) {
    (void)self;
    int slot = 0;
    // 第二个参数可选：等 PlayerHotBar(48) 回执的最长时间（毫秒）。
    // 这条回执只用来「确认并记日志」，切槽是否生效由发包顺序保证（见下面注释），
    // 所以调用方不需要诊断时可以给更短的窗口 —— 服务端不回声时白白等满 220ms，
    // 一个箱子一件物品就是 0.2s，几十件就是几秒。
    int waitMs = 220;
    if (!PyArg_ParseTuple(args, "i|i", &slot, &waitMs)) return NULL;
    if (slot < 0 || slot > 8) {
        SetApiError(ApiConnectionError, "slot must be in 0..8 (hotbar)");
        return NULL;
    }

    std::shared_ptr<ConnectInstance> inst = get_connect_or_null();
    if (!inst) {
        SetNotReadyError();
        return NULL;
    }

    // 一次性版本标记：用来在日志里确认「跑的是这套等待策略的二进制」。
    // 之前排查「改了却没变化」时，拿不到任何能区分新旧二进制的日志行。
    static bool s_policyLogged = false;
    if (!s_policyLogged) {
        s_policyLogged = true;
        LOG(LOG_INFO, "[setHeldItem] 等待策略 v2 生效：按「回声值==目标槽」确认，"
                      "连续 ", kEchoDeadMissNeed, " 次未确认后窗口压到 ", kEchoDeadWaitMs,
                      "ms（同一槽重复播不等待）");
    }

    // 只要一格就别整份拷：GetInventory 会把 36 格连同每格 Extra 原始 NBT 一起拷一份，
    // 而这里只用到 slot 那一格。GetSlot 是专为这种「收包/发包热路径的单格读」加的。
    SlotItem item{};
    const bool haveInventory =
        BlockDataStore::GetSlot(BlockDataStore::kWindowPlayerInventory,
                                static_cast<uint8_t>(slot & 0xFF), item);

    // 玩家实体运行时 ID：MobEquipment 认的是 runtime id（不是 unique id）。
    ClientInstance* ci = g_client_instance;
    uint64_t runtimeID = 0;
    if (ci && ci->getLocalPlayer()) {
        runtimeID = ci->getLocalPlayer()->GetSnapshot().entityRuntimeID;
    }
    if (runtimeID == 0) {
        SetApiError(ApiNotReadyError, "player runtime id is not available");
        return NULL;
    }

    // 只切选中槽 + 用 click_air 事务驱动服务端更新装备（对照 FFM，不发 MobEquipment）。
    // 回执序号基线：序号变化 = 服务端已把切槽结果推回来。
    const long long seqBefore = s_serverSlotSeq.load(std::memory_order_acquire);
    // ★ 服务端可能已经停在这一格 ★
    // 服务端只在「选中槽真的变了」时才回 PlayerHotBar(48)。目标槽与它当前选中
    // 槽相同时不会有任何回执，老代码就干等到窗口超时、报 server_slot=-1。
    // 这种情况本来就是生效的（/enchant 会打在这一格上），直接判确认。
    const int serverSlotBefore = s_serverSlot.load(std::memory_order_acquire);

    // ★ 账本必须在**发包之前**更新 ★
    // EngineResyncHeldItem()（收到 window 0 的 InventoryContent 时由收包线程调用）会按
    // s_heldSlot 重发一次 PlayerHotBar；账本留在旧槽时，切槽后的推送一到就把选中槽抢回
    // 上一件（服务端按序执行「新槽 → 旧槽」，最终停在旧槽），而 48 回执（新槽）已 confirmed
    // ⇒ 紧接着的 /enchant 打到上一件。提前写账本后 resync 只重发同一个新槽。
    // 顺手记「调用前的账本槽」：同一槽重复播不产生新回执，等窗口纯属白等（见 effWait）。
    int heldBefore = -1;
    {
        std::lock_guard<std::mutex> lock(s_heldMutex);
        heldBefore = s_heldSlot;
        s_heldSlot = slot;
        s_heldItem = item;
    }
    SendHeldBroadcast(inst, ci, static_cast<uint8_t>(slot), item, true);

    // ★ 等服务端回执（短等，不作阻塞条件）★
    // 服务端主线程按包序执行：PlayerHotBar(目标槽) 先于随后的 /enchant 被处理，
    // 所以「切槽是否生效」由发包顺序保证，不依赖这条回执。回执只用来确认/记日志。
    // 窗口取 220ms：抓包实测 48 回执在发出后 74~92ms 到达，慢的一次到 199ms；
    // 原来 80ms 的窗口正好切在分布中间，于是日志里大量「切手持未确认
    // (server_slot=-1)」—— 那是窗口太短，不是切槽失败。
    // 命中即提前 break（正常约 90ms），只有回执真的不来时才付满窗口。
    int serverSlot = -1;
    bool slotConfirmed = false;
    // 实际等待窗口：判定「本服不回 48」之后压到 kEchoDeadWaitMs（不压到 0，
    // 理由见上面 s_hotbarEchoDead 的说明）。waitMs=0/负值的调用方保持原语义。
    int effWait = waitMs;
    // ① 同一槽重复播：账本里上一次就已经是这个槽，服务端不会有任何新的 48 回执
    //    （它的选中槽没变），而发包顺序已经保证生效 —— 等满窗口只是白烧时间。
    //    实测：每波「切回传送带槽 0」220ms、「开箱前切空手」120ms，一轮 3 波就是
    //    ~1s，全等在这条根本不会到来的回执上。
    if (heldBefore >= 0 && heldBefore == slot) {
        effWait = 0;
    } else if (s_hotbarEchoDead.load(std::memory_order_relaxed) && effWait > kEchoDeadWaitMs) {
        effWait = kEchoDeadWaitMs;
    }
    {
        // 服务端已经停在这一格：不会有回执，但切槽本来就是生效的。
        if (serverSlotBefore == slot) {
            serverSlot = slot;
            slotConfirmed = true;
        }
        const long long deadline = SteadyMs() + (long long)(effWait < 0 ? 0 : (effWait > 500 ? 500 : effWait));
        long long seq = seqBefore;
        Py_BEGIN_ALLOW_THREADS
        for (; !slotConfirmed;) {
            const long long nowSeq = s_serverSlotSeq.load(std::memory_order_acquire);
            if (nowSeq != seq) {
                seq = nowSeq;
                serverSlot = s_serverSlot.load(std::memory_order_acquire);
                if (serverSlot == slot) { slotConfirmed = true; break; }
                // ★ 这是上一次切槽的回声，不是本次的结果 ★
                // 上一次调用（例如 _select_empty_hand 切空手槽 1）的回执可能晚到，
                // 窗口缩短后很容易落在本次等待里：值等于「本次之前服务端所在的槽」，
                // 说明它跟本次请求无关。若把它当成「服务端选了别的槽」，调用方会
                // 直接判这次锻造失败（实测 21:53 那轮就这样丢了 1 件下界合金剑）。
                // 归为「未确认」并继续等真正的回执。
                if (serverSlot == serverSlotBefore) serverSlot = -1;
            }
            if (SteadyMs() >= deadline) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(4));
        }
        Py_END_ALLOW_THREADS
        // 自适应统计（v2）：判据是「本次到底有没有被确认」，不看 seq 变没变 —— 本服的 48 是
        // 周期性重同步（一次会话 166 条），seq 几乎每次窗口都会变，旧判据（窗口内 seq 一次没变）
        // 永远不成立，判定永不生效。
        // 被确认（回声值 == 目标槽）→ 清零并撤销判定（自愈）；等满窗口仍未确认 → 计一次 miss，
        // 连续 kEchoDeadMissNeed 次后窗口压到 kEchoDeadWaitMs。会正常回声的服计数恒为 0，不误判。
        if (effWait > 0) {
            if (slotConfirmed) {
                s_hotbarEchoMiss.store(0, std::memory_order_relaxed);
                s_hotbarEchoDead.store(0, std::memory_order_relaxed);
            } else {
                const int miss = s_hotbarEchoMiss.fetch_add(1, std::memory_order_relaxed) + 1;
                if (miss >= kEchoDeadMissNeed &&
                    s_hotbarEchoDead.exchange(1, std::memory_order_relaxed) == 0) {
                    LOG(LOG_INFO, "[setHeldItem] 连续 ", miss,
                        " 次等满窗口都没等到「回声值 == 目标槽」(serverSlot=", serverSlot,
                        " 目标=", slot, ")：本服的 48 是周期重同步、不能用来确认切槽，"
                        "后续窗口压到 ", kEchoDeadWaitMs, "ms（一旦确认到手会自动恢复）");
                }
            }
        }
    }

    // 供开铁砧点击复用的「服务端确认空手槽」：只有切到空气、且回执确认
    // 才记录；切到任何有物品的槽都作废（否则点击链会拿物品槽当空手去点）。
    if (item.IsAir()) {
        if (slotConfirmed) s_confirmedEmptySlot.store(slot, std::memory_order_release);
    } else {
        s_confirmedEmptySlot.store(-1, std::memory_order_release);
    }

    LOG(LOG_VERBOSE, "[setHeldItem] slot=", slot, " runtimeID=", runtimeID,
        " netid=", item.NetworkID, " count=", (int)item.Count,
        " stack=", (item.HasStackID ? item.StackID : 0),
        " air=", (int)(item.IsAir() ? 1 : 0), " invCached=", (int)(haveInventory ? 1 : 0),
        " serverSlot=", serverSlot, " confirmed=", (int)slotConfirmed);

    PyObject* dict = PyDict_New();
    if (!dict) return NULL;
    dict_set_item(dict, "slot", PyLong_FromLong(slot));
    dict_set_item(dict, "network_id", PyLong_FromLong(item.NetworkID));
    dict_set_item(dict, "count", PyLong_FromLong(item.Count));
    dict_set_item(dict, "block_runtime_id", PyLong_FromLong(item.BlockRuntimeID));
    dict_set_item(dict, "stack_id", PyLong_FromLong(item.HasStackID ? item.StackID : 0));
    dict_set_item(dict, "server_slot", PyLong_FromLong(serverSlot));
    dict_set_item(dict, "confirmed", PyBool_FromLong(slotConfirmed ? 1 : 0));
    return dict;
}

// engine.broadcastHeld(slot) —— 主动把快捷栏第 slot 格的手持推给服务端与其他玩家。
// 复用 SendHeldBroadcast（click_air，对照 FFM）；镜像身份未知时拒绝，绝不发错误手持。
static PyObject* broadcast_held(PyObject* self, PyObject* args) {
    (void)self;
    int slot = 0;
    if (!PyArg_ParseTuple(args, "i", &slot)) return NULL;
    if (slot < 0 || slot > 8) {
        SetApiError(ApiConnectionError, "slot must be in 0..8 (hotbar)");
        return NULL;
    }
    std::shared_ptr<ConnectInstance> inst = get_connect_or_null();
    if (!inst) { SetNotReadyError(); return NULL; }

    // 只要一格就别整份拷：GetInventory 会把 36 格连同每格 Extra 原始 NBT 一起拷一份，
    // 而这里只用到 slot 那一格。GetSlot 是专为这种「收包/发包热路径的单格读」加的。
    SlotItem item{};
    BlockDataStore::GetSlot(BlockDataStore::kWindowPlayerInventory,
                            static_cast<uint8_t>(slot & 0xFF), item);
    if (item.IsIdentityUnknown()) {
        SetApiError(ApiNotReadyError,
                    "slot item identity unknown (air with stack id); wait for InventoryContent");
        return NULL;
    }

    ClientInstance* ci = g_client_instance;
    // 同 set_held_item：账本先写再发包，避免收包线程的 resync 把选中槽抢回旧槽。
    {
        std::lock_guard<std::mutex> lock(s_heldMutex);
        s_heldSlot = slot;
        s_heldItem = item;
    }
    SendHeldBroadcast(inst, ci, static_cast<uint8_t>(slot), item, true);

    PyObject* d = PyDict_New();
    if (!d) return NULL;
    dict_set_item(d, "slot", PyLong_FromLong(slot));
    dict_set_item(d, "network_id", PyLong_FromLong(item.NetworkID));
    dict_set_item(d, "count", PyLong_FromLong(item.Count));
    dict_set_item(d, "air", PyBool_FromLong(item.IsAir() ? 1 : 0));
    return d;
}

// engine.cachedContainerSlots(x, y, z)
// 零发包读「该坐标当前挂在客户端里的容器槽位」：数据来自已收到的
// ContainerOpen(46) 与其后的 InventoryContent(49)/InventorySlot，不点击、不开窗。
// 返回 None = 客户端没有这个坐标的窗口记录（已关窗/从没开过）；
// 否则 {window_id, window_type, container_id, has_content, slots:[...]}。
// 为什么需要它：Python 侧想「开箱后立刻知道槽位」只能固定 sleep 40ms，
// 想「写完后再验一次」只能重开一次窗 —— 两者都是纯等待，这里给一个只读快照。
static PyObject* cached_container_slots(PyObject* self, PyObject* args) {
    (void)self;
    int x = 0, y = 0, z = 0;
    if (!PyArg_ParseTuple(args, "iii", &x, &y, &z)) return NULL;

    ContainerOpenInfo info;
    std::vector<SlotItem> slots;
    bool hasContent = false;
    if (!BlockDataStore::GetContainerAt(BlockPos{ x, y, z }, info, slots, &hasContent)) {
        Py_RETURN_NONE;
    }

    PyObject* dict = PyDict_New();
    if (!dict) return NULL;
    dict_set_item(dict, "window_id", PyLong_FromLong(info.WindowID));
    dict_set_item(dict, "window_type", PyLong_FromLong(info.WindowType));
    dict_set_item(dict, "container_id",
                  PyLong_FromLong(info.HasContainerID ? info.ContainerID : 0));
    // has_content=false 表示「窗口开了但 InventoryContent 还没到」：
    // 调用方不能把空列表当成「空容器」，要按「还不知道」处理。
    dict_set_item(dict, "has_content", PyBool_FromLong(hasContent ? 1 : 0));

    PyObject* slotList = PyList_New((Py_ssize_t)slots.size());
    if (!slotList) { Py_DECREF(dict); return NULL; }
    for (size_t i = 0; i < slots.size(); ++i) {
        const SlotItem& s = slots[i];
        PyObject* sd = PyDict_New();
        if (!sd) { Py_DECREF(slotList); Py_DECREF(dict); return NULL; }
        dict_set_item(sd, "network_id", PyLong_FromLong(s.NetworkID));
        dict_set_item(sd, "count", PyLong_FromLong(s.Count));
        dict_set_item(sd, "metadata", PyLong_FromLong(s.Metadata));
        dict_set_item(sd, "block_runtime_id", PyLong_FromLong(s.BlockRuntimeID));
        dict_set_item(sd, "has_stack_id", PyBool_FromLong(s.HasStackID ? 1 : 0));
        dict_set_item(sd, "stack_id", PyLong_FromLong(s.StackID));
        dict_set_item(sd, "extra_hex", PyTextFromUtf8(HexEncode(s.Extra).c_str()));
        if (PyList_SetItem(slotList, (Py_ssize_t)i, sd) != 0) {
            Py_DECREF(sd);
            Py_DECREF(slotList);
            Py_DECREF(dict);
            return NULL;
        }
    }
    dict_set_item(dict, "slots", slotList);
    return dict;
}

static PyMethodDef kContainerMethods[] = {
    {"cachedContainerSlots", cached_container_slots, METH_VARARGS,
     "cachedContainerSlots(x, y, z) — read the container slots already cached for that block "
     "(no packets, no window). None when the client has no window record for it."},
    {"openContainer", open_container, METH_VARARGS, "Open container at (x, y, z) and return cached block data."},
    {"closeContainer", close_container, METH_VARARGS, "Close the container window opened at (x, y, z)."},
    {"closeAllContainers", close_all_containers, METH_NOARGS,
     "Close every open container window (host-side census, ignores Python bookkeeping). Returns count."},
    {"clickBlock", click_block, METH_VARARGS,
     "clickBlock(x, y, z[, block_name[, states_json[, settle_ms]]]) — send only the click chain (PlayerHotBar + InventoryTransaction + 2x PlayerAuthInput), no window polling. Returns {success, hash, hashSource, heldSlot, hotbar, candidates}."},
    {"broadcastHeld", broadcast_held, METH_VARARGS,
     "broadcastHeld(slot) — actively push hotbar slot 0..8 held item to the server and other players (click_air, FFM pattern)."},
    {"setHeldItem", set_held_item, METH_VARARGS,
     "setHeldItem(slot) — select hotbar slot 0..8 and push the held item to the server via a click_air transaction (FFM pattern) so other players see it."},
    {"itemStackMove", item_stack_move, METH_VARARGS, "Move an item to another empty slot of the same open container via ItemStackRequest(147), without touching its NBT."},
    {"itemTransfer", item_transfer, METH_VARARGS, "Cross-container ItemStackRequest(147) transfer; with newItem args it reports a custom craft result (only allowed while a crafting-type screen is open)."},
    {"stashHotbar", stash_hotbar, METH_VARARGS,
     "stashHotbar(slot, stackId, count[, dstSlot]) — move one hotbar item (0..8) into a free inventory slot (9..35) of container 12, frees the hotbar slot; needs a screen open (crafting-type), returns {status, slot, stack_id}."},
    {"resetStashCursor", reset_stash_cursor, METH_NOARGS,
     "resetStashCursor() — restart the stash target cursor at slot 9 (call after the stashed items were moved out of the inventory)."},
    {"renameStash", rename_stash, METH_VARARGS,
     "renameStash(slot, stackId, count, name, ax, ay, az) — one round trip: rename the hotbar item in an anvil (window must be open) AND land it in a free inventory slot (9..35), replacing the rename+stashHotbar pair; returns {status, slot, stack_id}."},
    {"ev65Counts", ev65_counts, METH_NOARGS,
     "ev65Counts() — host-parsed Event(65) counters: {seen, ok, add_fail, other_fail, last_err}. ok counts successful tickingarea events (they carry no area name)."},
    {"enchantViaScreen", enchant_via_screen, METH_VARARGS, "Atomically take an inventory item into an open crafting screen's input slot, report a custom craft result and place it back (anvil/crafting-table flow)."},
    {"transferBatch", transfer_batch, METH_VARARGS,
     "transferBatch(srcContainer, dstContainer, moves[, timeoutMs]) — send N independent Take requests inside ONE ItemStackRequest(147) packet and wait for all of them at once; moves = [(srcSlot, srcStackId, dstSlot, dstStackId, count), ...]; returns a list of {status, src_slot, src_stack_id, dst_slot, dst_stack_id}."},
    {"setVerboseLog", set_verbose_log, METH_VARARGS,
     "setVerboseLog(on) — toggle per-item detail logs ([anvil] send/resp/after-txn, successful transfers/stashes). Failure lines stay at INFO."},
    {NULL, NULL, 0, NULL}
};

int EngineRegisterContainerMethods(PyObject* module) {
    return EngineAddMethods(module, kContainerMethods);
}
