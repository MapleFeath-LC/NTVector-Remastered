#pragma once
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <set>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>
#include "CommandBlockUpdate.h"   // BlockPos
#include "ContainerOpen.h"        // ContainerOpenInfo
#include "InventoryContent.h"     // SlotItem

// 服务端方块数据线程安全缓存：按坐标索引的方块实体 NBT（包 56），
// 以及已打开的容器窗口（包 46 / 49，按 window id 兼按方块坐标索引）。
class BlockDataStore
{
public:
    static void StoreBlockActor(const BlockPos& pos,
                                const std::vector<uint8_t>& rawNbt,
                                const std::map<std::string, std::string>& fields);

    static void StoreContainerOpen(const ContainerOpenInfo& info);

    // 保存窗口内容，同时记录 InventoryContent 下发的 FullContainerName。
    // containerId 必须原样保存：ItemStackRequest 回写槽位时服务端要校验该 id。
    // 返回值 = **内容确实变了**（逐格不同的口径）。收包侧据此决定要不要重播手持：
    // 服务端在锻造链里会把同一份内容重发多次，没变就没必要再算一遍手持。
    static bool StoreContainerContent(uint8_t windowId, const std::vector<SlotItem>& slots,
                                      uint8_t containerId = 0,
                                      bool hasDynamicContainerId = false,
                                      uint32_t dynamicContainerId = 0);

    // 右值重载：收包侧直接把 pkt.Slots 移进来，省掉一次「36 格 × Extra 字节」的深拷贝
    // （锻造链里每一次 replaceitem / enchant 都会触发一条窗口 0 的 InventoryContent，
    //  每包都深拷一遍背包是纯白烧的分配器压力）。
    // 另外：内容与缓存**逐格相同**时不再覆盖、不 bump 版本号、不 notify —— 没变就没变更事件。
    static bool StoreContainerContent(uint8_t windowId, std::vector<SlotItem>&& slots,
                                      uint8_t containerId = 0,
                                      bool hasDynamicContainerId = false,
                                      uint32_t dynamicContainerId = 0);

    // Returns cached block entity data at pos; false if nothing cached yet.
    static bool GetBlockActor(const BlockPos& pos,
                              std::vector<uint8_t>& rawNbt,
                              std::map<std::string, std::string>& fields);

    // Returns the open-window info and slots for a container block position.
    static bool WaitContainerAt(const BlockPos& pos, ContainerOpenInfo& info,
                                std::vector<SlotItem>& slots,
                                int timeout_ms, bool requireContent = false);

    static bool GetContainerAt(const BlockPos& pos, ContainerOpenInfo& info,
                               std::vector<SlotItem>& slots, bool* hasContent = nullptr);

    // 服务端强制关闭窗口（ContainerClose 包 server_side=true）后清理该窗口，
    // 避免 GetContainerAt 继续返回陈旧的开窗信息/内容。
    static void RemoveWindow(uint8_t windowId);

    // 窗口 id 的单调事实：**0 恒为「玩家自身背包」**（其它 id 由服务端在 ContainerOpen 里分配）。
    // 这个 0 在本工程里被手写了 15 处、每处各抄一遍「窗口 0 = 玩家背包」的注释；
    // 收敛成一个名字，免得哪天有人按「容器窗口从 1 开始」的假设改坏其中一处，
    // 结果背包刷新不唤醒等待方、或把背包窗口当容器去 Close。
    static constexpr uint8_t kWindowPlayerInventory = 0;

    // 丢掉某坐标上的「坐标 -> 窗口」映射并清空该窗口内容。用于开容器前清理陈旧状态：
    // 上次留下的窗口不会被服务端复用，若不清理，点击后的轮询会立刻命中旧数据，
    // 把「没开」误判成「已开」，插件于是读到上一次的内容。
    static void ForgetContainerAt(const BlockPos& pos);

    // 列出当前所有「已开窗」的记录（按窗口 id 去重后的快照）。
    // 用途：连续开箱时，服务端只要还有窗口挂着就会静默忽略新的点方块包，
    // 因此点击前要先把这些窗口逐个 ContainerClose 掉。
    static void ListOpenWindows(std::vector<ContainerOpenInfo>& out);

    // 本会话累计出现过的**方块容器**窗口号（只收我们真正打开的容器）。
    static std::vector<uint8_t> SeenWindows();
    static void ClearSeenWindows();

    // 是不是「我们点方块打开的那个容器窗口」。
    // InventoryContent 每轮都会下发它们，但我们从没"打开"过，不能给它们发 Close。
    static bool IsBlockContainerWindow(int windowId);

    // 取玩家自身背包（window id 0）已收到的槽位；窗口 0 尚无内容时返回 false。
    static bool GetInventory(std::vector<SlotItem>& slots);

    // 快捷栏摘要：只取前 limit 格的「物品号/数量/stack id/extra 长度」。
    // 热路径专用 —— GetInventory 会把整份背包连同每格 Extra 字节一起拷成 Python
    // bytes，锻造链一件物品要读好几次背包，那笔拷贝就是主要开销。
    struct SlotSummary {
        int32_t  NetworkID = 0;
        uint16_t Count = 0;
        bool     HasStackID = false;
        int32_t  StackID = 0;
        uint32_t ExtraLen = 0;
    };
    static bool GetHotbar(std::vector<SlotSummary>& out, size_t limit = 9);

    // 只取单格：供收包侧热路径使用，不拷贝整份背包。
    static bool GetSlot(uint8_t windowId, uint8_t slot, SlotItem& out);

    // 玩家背包（window 0）内容的版本号：任何一条会改动窗口 0 的包
    // （InventoryContent / InventorySlot / ItemStackResponse 回填）都会 +1。
    // 锻造链用它把「轮询背包镜像」换成「回包到达即唤醒」。
    static uint64_t InventoryVersion();

    // 等到背包版本号 != afterVersion 或超时，返回当前版本号。
    // timeoutMs <= 0 时只做一次非阻塞读取。
    static uint64_t WaitInventoryChange(uint64_t afterVersion, int timeoutMs);

    // 单格写回：把某窗口的某一格改成给定物品（air 用默认构造的 SlotItem）。
    // 只回「哪一格变成了什么 stack_id」，本进程必须照着改自己的缓存，否则后续
    static bool SetSlot(uint8_t windowId, uint8_t slot, const SlotItem& item);

    // ItemStackResponse 回填：按 FullContainerName 的 container_id 更新窗口镜像里的单格。
    static bool ApplyStackResponseSlot(uint8_t containerId, uint8_t slot,
                                       int32_t stackId, uint8_t count);

    static void Clear();

private:
    static int64_t PackPos(const BlockPos& p);

    static std::mutex s_mutex;
    // 容器窗口/内容到达时 notify_all。与 s_mutex 同锁，故不存在「先查后等」的丢失唤醒。
    static std::condition_variable s_containerCv;

    // 方块实体 NBT 缓存容量上限（同 SubChunkClient 的子区块缓存思路：世界坐标是
    // 无界键空间，长会话跨越大世界会线性涨内存）。满后按**插入顺序**淘汰最旧的一条；
    static constexpr size_t kMaxBlockActors = 4096;

    // packed pos -> (raw nbt, flattened fields)
    static std::unordered_map<int64_t, std::pair<std::vector<uint8_t>, std::map<std::string, std::string>>> s_blockActors;
    // s_blockActors 的插入顺序（仅用于淘汰）
    static std::deque<int64_t> s_blockActorOrder;

    // window id -> open info / slots
    static std::unordered_map<uint8_t, ContainerOpenInfo> s_openInfo;
    static std::unordered_map<uint8_t, std::vector<SlotItem>> s_contents;

    // packed pos -> window id
    static std::unordered_map<int64_t, uint8_t> s_posToWindow;

    // 本会话**曾经**出现过的窗口号（只增不删）。
    static std::set<uint8_t> s_seenWindows;

    // 玩家背包（window 0）内容版本号，写入路径在同一把 s_mutex 下自增，
    // 与 s_containerCv 配对，不存在「先查后等」的丢失唤醒。
    static uint64_t s_invVersion;

    // 会话世代：Clear()（断线/重连）时 +1。
    // 用途：断线瞬间可能还有插件线程卡在 WaitContainerAt / WaitInventoryChange 的
    // wait_for 上。谓词只看「数据到没到」，数据被清空后条件永远不成立 ⇒ 只能白等到
    // 超时（实测最长 3s）。把世代纳入谓词后，Clear() 一 notify 就立刻返回 false。
    static uint64_t s_epoch;
};
