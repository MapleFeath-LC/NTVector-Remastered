#pragma once
#include "PacketBase.h"
#include "InventoryContent.h"   // SlotItem + pkt_io::WriteItem（网络物品堆栈）

// MobEquipmentPacket (0x1F = 31) **客户端 -> 服务端**：上报「本机玩家当前手里拿的是什么」。
//
// 为什么必须有这个包：服务端只在自己收到 MobEquipment 时才更新该玩家的装备状态，
// ⚠ item 必须与**服务端记录的该槽物品**一致（NetworkID / Count / Metadata /
class MobEquipment : public PacketBase
{
public:
    uint32_t ID() const override
    {
        return IDMobEquipment;
    }

    std::vector<unsigned char> Serializ() override
    {
        BinaryWriter bw(64);
        bw.WriteVarUInt32(ID());
        bw.WriteVarUInt64(EntityRuntimeID);
        pkt_io::WriteItem(bw, Item);
        bw.WriteUInt8(Slot);
        bw.WriteUInt8(SelectedSlot);
        bw.WriteUInt8(WindowID);
        return bw.vect();
    }

    uint64_t EntityRuntimeID = 0;
    SlotItem Item{};
    uint8_t  Slot         = 0;    // 0..8（快捷栏）
    uint8_t  SelectedSlot = 0;    // 0..8
    uint8_t  WindowID     = 0;    // 0 = inventory
};
