#pragma once
#include "PacketBase.h"
#include "ProtocolRead.h"
#include "InventoryContent.h"   // SlotItem + pkt_io::ReadItem

// InventorySlotPacket (0x32 = 50) **server -> client**：单个槽位变化。
// 线格式：varint window_id；varint slot；FullContainerName{container_id: u8, Option<u32>}；
//         Item storage_item；Item item。
//
// 为什么需要它：BlockDataStore 的窗口镜像原先只由 InventoryContent(49) **全量**刷新，
// 而服务端在「清背包 / 拾取 / 其它玩家动这个容器」时只发本包 ⇒ 镜像永远停在进服那一刻。
// 实测后果（两个都是真机踩到的）：
//   1) 背包早已被清空，镜像仍报「36 格全满」，插件找不到一个空槽；
//   2) 箱子槽位被 ItemStackRequest 搬走后镜像仍留着旧 stack id，
//      下一次请求被服务端判 FailedToValidateSrcSlot（status=49）。
class InventorySlot : public PacketBase
{
public:
    uint32_t ID() const override
    {
        return IDInventorySlot;
    }

    void Deserializ(const std::vector<unsigned char>& pack) override
    {
        BinaryReader br(pack.data(), pack.size(), BinaryReader::borrow);

        WindowID = static_cast<int32_t>(br.ReadVarUInt());
        Slot = static_cast<int32_t>(br.ReadVarUInt());

        // FullContainerName
        ContainerID = br.ReadUInt8();
        uint8_t hasDynamic = br.ReadUInt8();
        if (hasDynamic != 0) {
            HasDynamicContainerID = true;
            DynamicContainerID = br.ReadUInt32();
        }

        pkt_io::ReadItem(br, StorageItem);
        pkt_io::ReadItem(br, Item);
    }

    int32_t  WindowID = 0;
    int32_t  Slot = 0;
    uint8_t  ContainerID = 0;
    bool     HasDynamicContainerID = false;
    uint32_t DynamicContainerID = 0;
    SlotItem StorageItem{};
    SlotItem Item{};
};
