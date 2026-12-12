#include "BlockDataStore.h"

std::mutex BlockDataStore::s_mutex;
std::condition_variable BlockDataStore::s_containerCv;
std::unordered_map<int64_t, std::pair<std::vector<uint8_t>, std::map<std::string, std::string>>> BlockDataStore::s_blockActors;
std::deque<int64_t> BlockDataStore::s_blockActorOrder;
std::unordered_map<uint8_t, ContainerOpenInfo> BlockDataStore::s_openInfo;
std::set<uint8_t> BlockDataStore::s_seenWindows;
std::unordered_map<uint8_t, std::vector<SlotItem>> BlockDataStore::s_contents;
std::unordered_map<int64_t, uint8_t> BlockDataStore::s_posToWindow;
uint64_t BlockDataStore::s_invVersion = 0;
uint64_t BlockDataStore::s_epoch = 0;

int64_t BlockDataStore::PackPos(const BlockPos& p)
{
    // Minecraft-style block position packing (28/12/24 bits)
    return (static_cast<int64_t>(p.x & 0x3FFFFFF) << 38) |
           (static_cast<int64_t>(p.z & 0x3FFFFFF) << 12) |
           static_cast<int64_t>(p.y & 0xFFF);
}

void BlockDataStore::StoreBlockActor(const BlockPos& pos,
                                     const std::vector<uint8_t>& rawNbt,
                                     const std::map<std::string, std::string>& fields)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    const int64_t key = PackPos(pos);
    auto it = s_blockActors.find(key);
    if (it != s_blockActors.end())
    {
        // 已缓存：逐字段比较后再写。
        // 容器/告示牌的 BlockActorData 会在每次内容变化时重发同一条 NBT，
        // 原写法无条件 `= {rawNbt, fields}`（vector + map 双重复制 + 两次分配）；
        // 内容相同的重发（占多数）在这里直接短路。
        if (it->second.first != rawNbt) it->second.first = rawNbt;
        if (it->second.second != fields) it->second.second = fields;
        return;
    }
    // 容量上限：按插入顺序淘汰最旧的一条，保持内存不随世界探索范围线性增长。
    // 对同一个 key 重复 set 已在上面短路；队列里可能残留被淘汰后又被重新插入的
    // 旧 key，对不存在的 key 做 erase 是安全的 no-op，最多多淘汰一次。
    while (s_blockActors.size() >= kMaxBlockActors && !s_blockActorOrder.empty())
    {
        const int64_t oldest = s_blockActorOrder.front();
        s_blockActorOrder.pop_front();
        s_blockActors.erase(oldest);
    }
    s_blockActors.emplace(key, std::make_pair(rawNbt, fields));
    s_blockActorOrder.push_back(key);
}

void BlockDataStore::StoreContainerOpen(const ContainerOpenInfo& info)
{
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        // InventoryContent(49) 可能先于 ContainerOpen(46) 到达，并带来 FullContainerName
        // 里的真实 ContainerID。旧写法用只含基础字段的 ToInfo() 整体覆盖，把 49 存的
        // 真实 id 清零，导致潜影盒 ItemStackRequest 只能用硬编码 7 → status=50。
        // 这里合并保留已记录的容器 id / dynamic id。
        ContainerOpenInfo merged = info;
        auto old = s_openInfo.find(info.WindowID);
        if (old != s_openInfo.end() && old->second.HasContainerID) {
            merged.ContainerID = old->second.ContainerID;
            merged.HasContainerID = old->second.HasContainerID;
            merged.HasDynamicContainerID = old->second.HasDynamicContainerID;
            merged.DynamicContainerID = old->second.DynamicContainerID;
        }
        s_openInfo[info.WindowID] = merged;
        s_posToWindow[PackPos(info.Position)] = info.WindowID;
        if (IsBlockContainerWindow(info.WindowID)) s_seenWindows.insert((uint8_t)info.WindowID);
    }
    // 锁外唤醒：等待方被唤醒后要重新拿 s_mutex 才能读，notify 在锁内只会多一次
    // 争用（被唤醒的线程立刻又阻塞）。谓词由等待方自己复查，不存在丢失唤醒。
    s_containerCv.notify_all();
}

namespace {
// 单格逐字段比较（口径 = SlotItem 的全部可见字段）。
bool SlotItemEqual(const SlotItem& x, const SlotItem& y)
{
    return x.NetworkID == y.NetworkID && x.Count == y.Count &&
           x.Metadata == y.Metadata && x.HasStackID == y.HasStackID &&
           x.StackID == y.StackID && x.BlockRuntimeID == y.BlockRuntimeID &&
           x.Extra == y.Extra;
}

// 逐格比较两份窗口内容：数量、物品号、数量、元数据、stack id、Extra 字节。
// 只用于「内容没变就别覆盖」的短路，口径必须与 SlotItem 的全部可见字段一致。
bool SlotsEqual(const std::vector<SlotItem>& a, const std::vector<SlotItem>& b)
{
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (!SlotItemEqual(a[i], b[i])) return false;
    }
    return true;
}
}  // namespace

bool BlockDataStore::StoreContainerContent(uint8_t windowId, const std::vector<SlotItem>& slots,
                                           uint8_t containerId,
                                           bool hasDynamicContainerId,
                                           uint32_t dynamicContainerId)
{
    std::vector<SlotItem> copy(slots);
    return StoreContainerContent(windowId, std::move(copy), containerId,
                                 hasDynamicContainerId, dynamicContainerId);
}

bool BlockDataStore::StoreContainerContent(uint8_t windowId, std::vector<SlotItem>&& slots,
                                           uint8_t containerId,
                                           bool hasDynamicContainerId,
                                           uint32_t dynamicContainerId)
{
    bool changed = true;
    {
    std::lock_guard<std::mutex> lock(s_mutex);
    auto cur = s_contents.find(windowId);
    if (cur != s_contents.end() && SlotsEqual(cur->second, slots)) {
        // 逐格相同：不覆盖、不 bump 版本号、不 notify。
        // 锻造链里每次 replaceitem / enchant 都会收到一条窗口 0 的内容包，
        // 其中相当一部分只是「服务端重发同一份内容」—— 把它当成变更去唤醒等待方，
        // 会让 _wait_stack / _wait_ench_ids 白醒一轮再继续等。
        changed = false;
    } else {
        if (cur == s_contents.end()) s_contents.emplace(windowId, std::move(slots));
        else cur->second = std::move(slots);
        if (windowId == kWindowPlayerInventory) ++s_invVersion;   // 背包整包刷新：唤醒等镜像的锻造链
    }
    // 内容包也登记：本服多数点击不回 ContainerOpen，只回 InventoryContent。
    // 但必须过滤 —— 这个包还会下发 offhand(119) / armor(120) / hotbar(122) /
    if (IsBlockContainerWindow(windowId)) s_seenWindows.insert(windowId);

    // FullContainerName 随内容包一起下发，是 ItemStackRequest 回写该窗口时必须用的 id。
    // 本服多数点击只回 InventoryContent(49) 不回 ContainerOpen(46)，s_openInfo 里
    // 往往没有该 windowId；旧写法直接跳过，导致 ContainerID 恒为 0/Has=false，
    // Python 侧 itemTransfer 只能用硬编码 7，潜影盒回 status=50。
    // 这里在缺失时补建条目，把服务端下发的真实 id 存下来。
    auto it = s_openInfo.find(windowId);
    if (it == s_openInfo.end()) {
        ContainerOpenInfo fresh;
        fresh.WindowID = (int8_t)windowId;
        it = s_openInfo.emplace(windowId, fresh).first;
    }
    it->second.ContainerID = containerId;
    it->second.HasContainerID = true;
    it->second.HasDynamicContainerID = hasDynamicContainerId;
    it->second.DynamicContainerID = dynamicContainerId;
    }
    if (!changed) return false;
    // 锁外唤醒（理由同 StoreContainerOpen）：本服多数点击只回 49 不回 46，
    // 内容包才是「窗口真的开了」的主要信号，必须也唤醒等待方。
    s_containerCv.notify_all();
    return true;
}

bool BlockDataStore::GetInventory(std::vector<SlotItem>& slots)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    auto it = s_contents.find(0);   // window id 0 = 玩家背包
    if (it == s_contents.end()) return false;
    slots = it->second;
    return true;
}

bool BlockDataStore::GetHotbar(std::vector<SlotSummary>& out, size_t limit)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    auto it = s_contents.find(0);   // window id 0 = 玩家背包
    if (it == s_contents.end()) return false;
    const auto& all = it->second;
    const size_t n = all.size() < limit ? all.size() : limit;
    out.clear();
    out.reserve(n);
    for (size_t i = 0; i < n; ++i) {
        const SlotItem& s = all[i];
        SlotSummary d;
        d.NetworkID = s.NetworkID;
        d.Count = s.Count;
        d.HasStackID = s.HasStackID;
        d.StackID = s.StackID;
        d.ExtraLen = static_cast<uint32_t>(s.Extra.size());
        out.push_back(d);
    }
    return true;
}

bool BlockDataStore::GetSlot(uint8_t windowId, uint8_t slot, SlotItem& out)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    auto it = s_contents.find(windowId);
    if (it == s_contents.end()) return false;
    if (slot >= it->second.size()) return false;
    out = it->second[slot];
    return true;
}

bool BlockDataStore::SetSlot(uint8_t windowId, uint8_t slot, const SlotItem& item)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    auto it = s_contents.find(windowId);
    if (it == s_contents.end()) return false;
    if (slot >= it->second.size()) return false;
    // 逐字段相同 ⇒ 不是变更：不覆盖、不 bump 版本号。
    // 服务端在锻造链里会重复下发同一格（InventorySlot 与内容包叠加），
    // 每次都 bump 等于把 _wait_stack 的等待方白唤醒一轮（唤醒要过 GIL）。
    if (SlotItemEqual(it->second[slot], item)) return true;
    it->second[slot] = item;
    if (windowId == kWindowPlayerInventory) ++s_invVersion;
    return true;
}

// ItemStackRequest 成功后按 FullContainerName 回填单格。
// 不接这条路的话，物品被 ItemStackRequest 搬走后镜像仍留着旧 stack id，
// 下一次请求会被服务端判 FailedToValidateSrcSlot（实测 status=49）。
bool BlockDataStore::ApplyStackResponseSlot(uint8_t containerId, uint8_t slot,
                                            int32_t stackId, uint8_t count)
{
    std::lock_guard<std::mutex> lock(s_mutex);

    uint8_t windowId = 0;
    uint8_t realSlot = slot;

    if (containerId == 28) {          // hotbar：窗口 0 的 0~8
        windowId = 0;
    } else if (containerId == 29) {   // inventory：窗口 0 里从 9 起
        windowId = 0;
        realSlot = static_cast<uint8_t>(slot + 9);
    } else if (containerId == 12) {   // hotbar_and_inventory：窗口 0 的 0~35
        windowId = 0;
    } else {
        // 其它容器（箱子 7 / 铁砧 0 等）：按已开窗口里记录的 ContainerID 反查。
        bool found = false;
        for (auto it = s_openInfo.begin(); it != s_openInfo.end(); ++it) {
            if (it->second.ContainerID == containerId) {
                windowId = it->first;
                found = true;
                break;
            }
        }
        if (!found) return false;
    }

    auto it = s_contents.find(windowId);
    if (it == s_contents.end()) return false;
    if (realSlot >= it->second.size()) return false;

    SlotItem& cur = it->second[realSlot];
    if (stackId == 0) {
        // 服务端说这格空了。注意：不能用 cur.IsAir() 判断，镜像里可能是旧物品。
        if (SlotItemEqual(cur, SlotItem{})) {
            return true;   // 已经是「空」：不是变更，不动版本号
        }
        cur = SlotItem{};
        if (windowId == kWindowPlayerInventory) ++s_invVersion;
        return true;
    }
    // 只更新服务端明确回给我们的两个字段；物品身份（network id / NBT）响应里没有，
    // 不能猜。后续步骤一律用响应里的 stack id，不读镜像里的这一格。
    if (cur.HasStackID && cur.StackID == stackId && cur.Count == count) {
        return true;   // 状态已一致：不 bump（27 件 × 2 槽的批量回填能省掉几十次白唤醒）
    }
    cur.StackID = stackId;
    cur.HasStackID = true;
    cur.Count = count;
    if (windowId == kWindowPlayerInventory) ++s_invVersion;
    return true;
}

bool BlockDataStore::GetBlockActor(const BlockPos& pos,
                                   std::vector<uint8_t>& rawNbt,
                                   std::map<std::string, std::string>& fields)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    auto it = s_blockActors.find(PackPos(pos));
    if (it == s_blockActors.end()) return false;
    rawNbt = it->second.first;
    fields = it->second.second;
    return true;
}

bool BlockDataStore::WaitContainerAt(const BlockPos& pos, ContainerOpenInfo& info,
                                     std::vector<SlotItem>& slots,
                                     int timeout_ms, bool requireContent)
{
    const int64_t key = PackPos(pos);
    // 谓词：该坐标已登记窗口，且（需要内容时）内容也已到达。
    // 全部在 s_mutex 保护下读取，与 StoreContainerOpen/StoreContainerContent 的
    // 写入同一把锁 —— 因此「先查后等」之间不可能丢失唤醒。
    auto ready = [&](uint8_t& outWindow) -> bool {
        auto it = s_posToWindow.find(key);
        if (it == s_posToWindow.end()) return false;
        outWindow = it->second;
        if (requireContent && s_contents.find(outWindow) == s_contents.end()) return false;
        return true;
    };

    std::unique_lock<std::mutex> lock(s_mutex);
    const uint64_t epochAtEntry = s_epoch;
    uint8_t windowId = 0;
    if (!ready(windowId)) {
        if (timeout_ms <= 0) return false;
        s_containerCv.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                               [&] { return ready(windowId) || s_epoch != epochAtEntry; });
        // 断线/重连把缓存清了：条件永远不会再成立，别当成「等到了」。
        if (s_epoch != epochAtEntry) return false;
        // 谓词可能因超时返回 false，这里必须复查一次：wait_for 带谓词超时返回 false
        // 表示「条件不成立」，而不是「等到了」，不能直接当成成功。
        if (!ready(windowId)) return false;
    }

    auto oit = s_openInfo.find(windowId);
    if (oit != s_openInfo.end()) info = oit->second;
    auto cit = s_contents.find(windowId);
    if (cit != s_contents.end()) slots = cit->second;
    return true;
}

bool BlockDataStore::GetContainerAt(const BlockPos& pos, ContainerOpenInfo& info,
                                    std::vector<SlotItem>& slots, bool* hasContent)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    auto it = s_posToWindow.find(PackPos(pos));
    if (it == s_posToWindow.end()) return false;
    uint8_t windowId = it->second;

    auto oit = s_openInfo.find(windowId);
    if (oit != s_openInfo.end()) info = oit->second;

    auto cit = s_contents.find(windowId);
    if (hasContent) *hasContent = cit != s_contents.end();
    if (cit != s_contents.end()) slots = cit->second;

    return true;
}

void BlockDataStore::RemoveWindow(uint8_t windowId)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    s_openInfo.erase(windowId);
    s_contents.erase(windowId);
    // 也从「已见」里删掉：这个窗口已经关过了，收尾普查时不该再发一次 Close。
    // 不删的话「按坐标单点关」+「按窗口号普查」会对同一个窗口各发一条，
    // 服务端逐条回 onContainerClose —— 日志成对重复。
    s_seenWindows.erase(windowId);
    for (auto it = s_posToWindow.begin(); it != s_posToWindow.end();) {
        if (it->second == windowId) it = s_posToWindow.erase(it);
        else ++it;
    }
    if (windowId == BlockDataStore::kWindowPlayerInventory) {
        ++s_invVersion;
        s_containerCv.notify_all();
    }
}

void BlockDataStore::ForgetContainerAt(const BlockPos& pos)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    auto it = s_posToWindow.find(PackPos(pos));
    if (it == s_posToWindow.end()) return;
    uint8_t windowId = it->second;
    s_openInfo.erase(windowId);
    s_contents.erase(windowId);
    s_seenWindows.erase(windowId);   // 同上：关过的窗口不再进普查清单
    s_posToWindow.erase(it);
    if (windowId == BlockDataStore::kWindowPlayerInventory) {
        ++s_invVersion;
        s_containerCv.notify_all();
    }
}

void BlockDataStore::ListOpenWindows(std::vector<ContainerOpenInfo>& out)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    out.clear();
    out.reserve(s_openInfo.size());
    for (auto it = s_openInfo.begin(); it != s_openInfo.end(); ++it) {
        out.push_back(it->second);
    }
}

bool BlockDataStore::IsBlockContainerWindow(int windowId)
{
    // 1..100 = protocol.json 里的 first..last，服务端按需分配的方块容器窗口。
    // 119 offhand / 120 armor / 122 hotbar / 123 fixed_inventory / 124 ui 是
    // 常驻伪窗口；0 = 玩家背包；负数 = 合成/交易/铁砧这类格子。全部排除。
    return windowId >= 1 && windowId <= 100;
}

std::vector<uint8_t> BlockDataStore::SeenWindows()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    return std::vector<uint8_t>(s_seenWindows.begin(), s_seenWindows.end());
}

void BlockDataStore::ClearSeenWindows()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    s_seenWindows.clear();
}

void BlockDataStore::Clear()
{
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        s_blockActors.clear();
        s_blockActorOrder.clear();
        s_openInfo.clear();
        s_contents.clear();
        s_posToWindow.clear();
        s_seenWindows.clear();
        ++s_invVersion;
        // 世代 +1：断线时把卡在 WaitContainerAt / WaitInventoryChange 的插件线程
        // 立刻放出来（否则它们要白等到各自超时，最长 3s）。整齐清零时顺带把
        // 淘汰队列/索引一起复位，避免下一次进服复用旧的插入顺序。
        ++s_epoch;
    }
    s_containerCv.notify_all();
}

uint64_t BlockDataStore::InventoryVersion()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    return s_invVersion;
}

uint64_t BlockDataStore::WaitInventoryChange(uint64_t afterVersion, int timeoutMs)
{
    std::unique_lock<std::mutex> lock(s_mutex);
    const uint64_t epochAtEntry = s_epoch;
    if (s_invVersion == afterVersion && timeoutMs > 0) {
        s_containerCv.wait_for(lock, std::chrono::milliseconds(timeoutMs),
                               [&] { return s_invVersion != afterVersion || s_epoch != epochAtEntry; });
    }
    return s_invVersion;
}
