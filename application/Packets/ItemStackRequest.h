#pragma once
#include "PacketBase.h"
#include "InventoryContent.h"   // SlotItem + pkt_io::WriteItem（craft_results 携带物品用）
#include <string>
#include <vector>

//  ItemStackRequestPacket (0x93 = 147) **客户端 -> 服务端**
// ---- 容器槽位类型（ContainerSlotType，u8）：两套编号，踩过最大的坑 ----
//   * Bedrock 协议表：container=6, inventory=29, shulker=30 …
//   * 网易端实际下发：容器族整体 +1 —— container=7, inventory=30, shulker=31
// runtime 一律用网易编号（Python 侧直传 u8）。曾按协议表把 shulker 写 30、inventory 写 29，
// 结果潜影盒内容写不进去（服务端按 inventory 解释，写进了背包）。
// 背包族（hotbar_and_inventory=12 / hotbar=28）实测与协议一致，没有被 +1。
enum StackRequestContainer : uint8_t {
    kContAnvilInput         = 0,    // anvil_input
    kContAnvilMaterial      = 1,    // anvil_material
    kContAnvilResult        = 2,    // anvil_result
    kContLevelEntity        = 7,    // container：箱子/木桶/漏斗…（网易；协议 6）
    kContShulker            = 31,   // shulker：潜影盒专用（网易；协议 30）—— 不要写成 30
    kContHotbarAndInventory = 12,   // hotbar_and_inventory（背包 + 快捷栏，实测与协议一致）
    kContCraftingInput      = 13,   // crafting_input
    kContCraftingOutputPreview = 14, // crafting_output_preview（**不是** created_output）
    kContHotbar             = 28,   // hotbar（1.21.120 协议；旧注释写 29 是错的）
    kContInventory          = 30,   // inventory（网易；协议 29）—— 不要写成 29
    kContCreatedOutput      = 61,   // created_output：服务端放合成结果的容器（原先误写 14）
    // 合成/附魔结果的临时容器（服务端把「刚做出的物品」放在这里，槽位固定 0x32）。
    // 网易端的该编号同样带偏移，故调用方可显式传入；此常量只作默认值。
    kContCraftResultOut     = 61,   // created_output（网易编号）
};

// ---- action 类型（StackRequestActionType，u8）----
enum StackRequestActionType : uint8_t {
    kSRTake        = 0,
    kSRPlace       = 1,
    kSRDrop        = 3,
    kSRDestroy     = 4,
    kSRConsume     = 5,
    kSROptional    = 15,   // craft_recipe_optional
    kSRCraftResults = 19,  // craft_results_deprecated：**唯一可携带自定义 ItemStack 的 action**
};

struct StackRequestSlotInfo {
    uint8_t ContainerID = 0;                 // StackRequestContainer
    bool    HasDynamicContainerID = false;   // Option<u32> 的「有值」位
    uint32_t DynamicContainerID = 0;
    uint8_t Slot = 0;
    int32_t StackID = 0;                     // zigzag32；0 = 空
};

// 一个 action。字段按类型复用（不做 union：这里每次请求只有个位数 action，
// 内存与可读性都不值得为它引入 union / variant）。
struct StackRequestAction {
    uint8_t Type = kSRPlace;

    // take(0) / place(1) / drop(3) / destroy(4) / consume(5)
    uint8_t            Count = 0;          // u8
    StackRequestSlotInfo Source{};         // take/place/drop/destroy/consume 都有
    StackRequestSlotInfo Destination{};    // take/place 才有
    bool               Randomly = false;   // drop 才有

    // optional(15)
    uint32_t RecipeNetworkID = 0;          // varint
    int32_t  FilterStringIndex = 0;        // li32（定长小端 4 字节）

    // craft_results_deprecated(19)：客户端上报的合成/附魔结果物品。
    // 原版客户端在附魔时也会发这个（协议注释原文），服务端按结果物品落进 created_output。
    std::vector<SlotItem> ResultItems;
    uint8_t               TimesCrafted = 1;
};

struct ItemStackRequestEntry {
    int32_t                    RequestID = 0;   // zigzag32
    std::vector<StackRequestAction> Actions;
    std::vector<std::string>   CustomNames;     // 与 actions 里的 filter_string_index 配对
    // 1.21.x 新增：ItemStackRequest 末尾的 cause（li32 枚举，0 = chat_public）。
    // ⚠ 漏写会让服务端读越界并以 bad_packet 断开（实测 reason=90）。
    int32_t                    Cause = 0;
};

class ItemStackRequest : public PacketBase
{
public:
    uint32_t ID() const override
    {
        return IDItemStackRequest;
    }

    std::vector<unsigned char> Serializ() override
    {
        BinaryWriter bw(256);
        bw.WriteVarUInt32(ID());

        bw.WriteVarUInt(static_cast<unsigned int>(Requests.size()));
        for (size_t i = 0; i < Requests.size(); i++) {
            const ItemStackRequestEntry& r = Requests[i];
            bw.WriteVarInt(r.RequestID);

            bw.WriteVarUInt(static_cast<unsigned int>(r.Actions.size()));
            for (size_t j = 0; j < r.Actions.size(); j++) {
                const StackRequestAction& a = r.Actions[j];
                if (!WriteAction(bw, a)) return std::vector<unsigned char>();
            }

            bw.WriteVarUInt(static_cast<unsigned int>(r.CustomNames.size()));
            for (size_t j = 0; j < r.CustomNames.size(); j++) {
                bw.WriteStringUTF(r.CustomNames[j]);
            }
            bw.WriteUInt32(static_cast<unsigned int>(r.Cause));   // li32
        }
        return bw.vect();
    }

    // 返回 false = 该 action 类型本文件未覆盖（**不写半个包**）
    static bool IsActionSupported(uint8_t type) {
        return type == kSRTake || type == kSRPlace || type == kSRDrop ||
               type == kSRDestroy || type == kSRConsume || type == kSROptional ||
               type == kSRCraftResults;
    }

    std::vector<ItemStackRequestEntry> Requests;

private:
    // craft_results_deprecated 的 result_items 用的是 ItemLegacy（协议 JSON 原文）：
    //   network_id(zigzag32) | count(lu16) | metadata(varint) | block_runtime_id(zigzag32)
    //   | extra(varint 长度 + 原始字节)
    // ⚠ 与 pkt_io::WriteItem 的 Item 不同：ItemLegacy **没有** has_stack_id / stack_id。
    //   若照 Item 写，服务端会把 has_stack_id 当成 block_runtime_id 读，整包错位。
    static void WriteItemLegacy(BinaryWriter& bw, const SlotItem& item) {
        bw.WriteVarInt(item.NetworkID);
        if (item.NetworkID == 0) return;

        bw.WriteUInt16(item.Count);
        bw.WriteVarUInt32(item.Metadata);
        bw.WriteVarInt(item.BlockRuntimeID);
        bw.WriteVarUInt32(static_cast<unsigned int>(item.Extra.size()));
        if (!item.Extra.empty()) {
            bw.Write(item.Extra.data(), item.Extra.size());
        }
    }

    static void WriteSlotInfo(BinaryWriter& bw, const StackRequestSlotInfo& s) {
        bw.WriteUInt8(s.ContainerID);
        // FullContainerName.dynamic_container_id : Option<u32>
        bw.WriteBool(s.HasDynamicContainerID);
        if (s.HasDynamicContainerID) bw.WriteUInt32(s.DynamicContainerID);
        bw.WriteUInt8(s.Slot);
        bw.WriteVarInt(s.StackID);
    }

    static bool WriteAction(BinaryWriter& bw, const StackRequestAction& a) {
        bw.WriteUInt8(a.Type);
        switch (a.Type) {
        case kSRTake:
        case kSRPlace:
            bw.WriteUInt8(a.Count);
            WriteSlotInfo(bw, a.Source);
            WriteSlotInfo(bw, a.Destination);
            return true;
        case kSRDrop:
            bw.WriteUInt8(a.Count);
            WriteSlotInfo(bw, a.Source);
            bw.WriteBool(a.Randomly);
            return true;
        case kSRDestroy:
        case kSRConsume:
            bw.WriteUInt8(a.Count);
            WriteSlotInfo(bw, a.Source);
            return true;
        case kSROptional:
            bw.WriteVarUInt(a.RecipeNetworkID);                  // varint
            bw.WriteUInt32(static_cast<unsigned int>(a.FilterStringIndex));  // li32
            return true;
        case kSRCraftResults:
            // craft_results_deprecated：varint 物品数 + ItemLegacy[] + u8 times_crafted
            bw.WriteVarUInt(static_cast<unsigned int>(a.ResultItems.size()));
            for (size_t i = 0; i < a.ResultItems.size(); i++) {
                WriteItemLegacy(bw, a.ResultItems[i]);
            }
            bw.WriteUInt8(a.TimesCrafted);
            return true;
        default:
            return false;
        }
    }
};
