#pragma once
#include "PacketBase.h"
#include <string>
#include <vector>

//  ItemStackResponsePacket (0x94 = 148) **服务端 -> 客户端**
//
//  `DropItemFromHotBar` / `UseAnvil` 发完 ItemStackRequest 后必须等本包，
//  ⚠ 计数全部按「不可信输入」处理并设上限：短包/畸形包只会得到空结果，不会 OOM。

struct ItemStackResponseSlotInfo {
    uint8_t     Slot = 0;
    uint8_t     HotbarSlot = 0;
    uint8_t     Count = 0;
    int32_t     ItemStackID = 0;               // 0 = 该格为空
    std::string CustomName;
    std::string FilteredCustomName;
    int32_t     DurabilityCorrection = 0;
};

struct ItemStackResponseContainer {
    uint8_t                                  SlotType = 0;   // StackRequestContainer
    bool                                     HasDynamicContainerID = false;
    uint32_t                                 DynamicContainerID = 0;
    std::vector<ItemStackResponseSlotInfo>   Slots;
};

struct ItemStackResponseEntry {
    uint8_t                                   Status = 0;     // 0 = ok, 1 = error
    int32_t                                   RequestID = 0;
    std::vector<ItemStackResponseContainer>   Containers;     // Status != 0 时为空
};

class ItemStackResponse : public PacketBase
{
public:
    uint32_t ID() const override
    {
        return IDItemStackResponse;
    }

    void Deserializ(const std::vector<unsigned char>& pack) override
    {
        Deserializ(pack.data(), pack.size());
    }

    // 直接从「包体指针 + 长度」解析：ItemStackResponse(148) 在收包线程上按裸指针
    // 传进来，原来要先 vector(body, body+len) 拷一份才能喂给上面那个重载 ——
    // 每条应答一次 malloc+memcpy，纯属白费（BinaryReader 本来就是借用的）。
    void Deserializ(const unsigned char* data, size_t size)
    {
        Responses.clear();
        BinaryReader br(data, size, BinaryReader::borrow);

        uint64_t n = br.ReadVarUInt();
        if (n > 64) n = 64;                        // sanity cap
        Responses.reserve(static_cast<size_t>(n));

        for (uint64_t i = 0; i < n; i++) {
            if (br.remaining() == 0) break;

            ItemStackResponseEntry e{};
            e.Status = br.ReadUInt8();
            e.RequestID = static_cast<int32_t>(br.ReadZigZag32());

            if (e.Status == 0) {
                uint64_t c = br.ReadVarUInt();
                if (c > 64) c = 64;
                // ⚠ reserve 也要按剩余字节数夹紧：包内声明的计数完全不可信。
                // 原来只按固定上限夹（c<=64），但下面每个 container 还会
                // reserve(s<=512) 个槽（SlotInfo 约 45 字节）：一个几十字节的恶意包
                // 可以放大到 ~180 MB（64×64个 container × 512 槽）。
                // 每个 container 至少占 3 字节（SlotType+hasDyn+count），以此估算上界。
                if (c > br.remaining() / 3) c = br.remaining() / 3;
                e.Containers.reserve(static_cast<size_t>(c));

                for (uint64_t j = 0; j < c; j++) {
                    if (br.remaining() == 0) break;

                    ItemStackResponseContainer cont{};
                    cont.SlotType = br.ReadUInt8();
                    uint8_t hasDyn = br.ReadUInt8();
                    if (hasDyn != 0) {
                        cont.HasDynamicContainerID = true;
                        cont.DynamicContainerID = br.ReadUInt32();
                    }

                    uint64_t s = br.ReadVarUInt();
                    if (s > 512) s = 512;
                    // 同上：每个 SlotInfo 至少占 5 字节（Slot/HotbarSlot/Count/StackID/空位），
                    // 按剩余字节数夹紧后再 reserve。
                    if (s > br.remaining() / 5) s = br.remaining() / 5;
                    cont.Slots.reserve(static_cast<size_t>(s));

                    for (uint64_t k = 0; k < s; k++) {
                        if (br.remaining() == 0) break;
                        ItemStackResponseSlotInfo si{};
                        si.Slot                 = br.ReadUInt8();
                        si.HotbarSlot           = br.ReadUInt8();
                        si.Count                = br.ReadUInt8();
                        si.ItemStackID          = static_cast<int32_t>(br.ReadZigZag32());
                        si.CustomName           = br.ReadString();
                        si.FilteredCustomName   = br.ReadString();
                        si.DurabilityCorrection = static_cast<int32_t>(br.ReadZigZag32());
                        cont.Slots.push_back(std::move(si));
                    }
                    e.Containers.push_back(std::move(cont));
                }
            }
            Responses.push_back(std::move(e));
        }
    }

    std::vector<ItemStackResponseEntry> Responses;
};
