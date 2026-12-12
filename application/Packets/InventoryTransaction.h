#pragma once
#include "PacketBase.h"
#include "CommandBlockUpdate.h"   // BlockPos
#include "InventoryContent.h"     // SlotItem / pkt_io::WriteItem

// InventoryTransactionPacket (0x1E) client -> server。
// 线格式（逐字段对照 flowers-for-machines 1.21.90 的
// ⚠ legacy_request_id 必须写 0：写非 0（旧实现恒 -1）会让服务端走 legacy 事务分支，
//   直接以 reason=90 (bad_packet) 断线 —— 与 1.21.90 参考实现「一律 0」不兼容。
// ⚠ click_air（ActionType=1）用于 `UseHotbarItem`：此时 held_item 必须带真实物品 +
//   hotbar_slot，否则服务端按「空手点空气」处理，消耗不掉也不生效。
class InventoryTransaction : public PacketBase
{
public:
    uint32_t ID() const override
    {
        return IDInventoryTransaction;
    }

    std::vector<unsigned char> Serializ() override
    {
        BinaryWriter bw(256);

        // packet id
        bw.WriteVarUInt32(ID());

        // legacy_request_id = 0 (zigzag32)：现代事务，不写 legacy 槽位列表
        bw.WriteVarInt(LegacyRequestID);
        if (LegacyRequestID != 0) {
            // 仅当显式要求 legacy 事务时才写列表（本工程无此场景，恒 0 条）
            bw.WriteVarUInt32(0);
        }

        // transaction_type = 2 (item_use) - plain unsigned varint
        bw.WriteVarUInt32(2);

        // actions: 0 entries (varint count)
        bw.WriteVarUInt32(0);

        // --- TransactionUseItem ---
        // action_type: 0 = click_block, 1 = click_air
        bw.WriteVarUInt32(static_cast<uint32_t>(ActionType));

        // trigger_type: 1 = player_input（参考实现的点击一律按玩家输入上报）
        bw.WriteVarUInt32(static_cast<uint32_t>(TriggerType));

        // block position (x/z zigzag32, y unsigned varint - BlockCoordinates)
        bw.WriteVarInt(BlockPosition.x);
        bw.WriteVarUInt(static_cast<uint32_t>(BlockPosition.y));
        bw.WriteVarInt(BlockPosition.z);

        // face (zigzag32)：click_block 用 0（参考实现 ClickBlock 传 blockFace=0）
        bw.WriteVarInt(BlockFace);

        // hotbar slot (zigzag32)
        bw.WriteVarInt(HotbarSlot);

        // held item（air -> 单个 zigzag32 0；click_air 时带真实物品）
        pkt_io::WriteItem(bw, HeldItem);

        // player position
        bw.WriteVec3(PlayerPosition);

        // click point on the block face
        bw.WriteVec3(WorldPosition);

        // block runtime id (varint)：click_block 时是「被点方块的 hash」，默认 0 = 不校验
        bw.WriteVarUInt32(static_cast<uint32_t>(BlockRuntimeID));

        // client_prediction: 1 = success（参考实现点击时按「预测成功」上报）
        bw.WriteVarUInt32(static_cast<uint32_t>(ClientPrediction));

        return bw.vect();
    }

    BlockPos BlockPosition{};          // container block position
    int      BlockFace    = 0;       // face clicked（0 = 参考实现 ClickBlock 的取值）
    int      HotbarSlot   = 0;       // hotbar slot used for the click
    Vec3     PlayerPosition{};       // player position at click time
    Vec3     WorldPosition{};        // exact click point on the block face

    // ---- 参数化扩展（默认值 = 1.21.90 参考实现 click_block 的取值）----
    int      ActionType   = 0;       // 0 = click_block, 1 = click_air
    SlotItem HeldItem{};             // 手持物品；air 时序列化为单个 0 字节
    int32_t  BlockRuntimeID = 0;     // 被点方块的 hash（0 = 不校验）
    int      LegacyRequestID = 0;    // 0 = 现代事务（不要改成 -1）
    int      TriggerType  = 1;       // 1 = player_input
    int      ClientPrediction = 1;   // 1 = success
};
