#pragma once
#include "PacketBase.h"
#include "InventoryContent.h"     // SlotItem / pkt_io::WriteItem

// InventoryTransactionPacket (0x1E) —— transaction_type = 0 (Normal) 分支。
//
struct InventoryActionEntry
{
    uint32_t SourceType = 0;      // 0 = container
    int32_t  WindowID = 0;        // SourceType == 0 时写入
    uint32_t Slot = 0;
    SlotItem OldItem;
    SlotItem NewItem;
};

class InventoryTransactionNormal : public PacketBase
{
public:
    uint32_t ID() const override
    {
        return IDInventoryTransaction;
    }

    std::vector<unsigned char> Serializ() override
    {
        BinaryWriter bw(256);
        bw.WriteVarUInt32(ID());
        bw.WriteVarInt(LegacyRequestID);          // zigzag32：0
        bw.WriteVarUInt32(TransactionType);       // 0 = normal
        bw.WriteVarUInt32(static_cast<uint32_t>(Actions.size()));
        for (size_t i = 0; i < Actions.size(); ++i) {
            const InventoryActionEntry& a = Actions[i];
            bw.WriteVarUInt32(a.SourceType);
            if (a.SourceType == 0) {
                bw.WriteVarInt(a.WindowID);       // zigzag32
            }
            else if (a.SourceType == 2) {
                bw.WriteVarUInt32(0);             // source_flags
            }
            bw.WriteVarUInt32(a.Slot);
            pkt_io::WriteItem(bw, a.OldItem);
            pkt_io::WriteItem(bw, a.NewItem);
        }
        return bw.vect();
    }

    void Deserializ(const std::vector<unsigned char>& pack) override
    {
        // 只发不收：服务端用 InventoryTransaction / InventoryContent 回包，不走本类。
        (void)pack;
    }

    int32_t LegacyRequestID = 0;
    uint32_t TransactionType = 0;                 // 0 = normal
    std::vector<InventoryActionEntry> Actions;
};
