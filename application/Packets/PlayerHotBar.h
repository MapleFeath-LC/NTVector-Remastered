#pragma once
#include "PacketBase.h"
#include "ProtocolRead.h"

// PlayerHotBarPacket (0x30 = 48)：切换/同步当前选中的快捷栏槽位（双向）。
//   客户端 -> 服务端：请求选中槽位（我们切手持用）。
//   服务端 -> 客户端：**回执/校正**当前选中槽。实测每次切槽后 80–120ms 回一条，
//   偶尔会主动把槽改掉（如槽 8 -> 0），是服务端侧选中状态的唯一权威来源。
//
// ⚠ 历史：本工程曾在 `Packets/InventoryPackets.h` 另有一个**同名旧类**（线格式按
// （完整说明见 _comment_backup 同名文件）
class PlayerHotBar : public PacketBase
{
public:
    uint32_t ID() const override
    {
        return IDPlayerHotBar;
    }

    std::vector<unsigned char> Serializ() override
    {
        BinaryWriter bw(16);
        bw.WriteVarUInt32(ID());
        bw.WriteVarUInt(static_cast<unsigned int>(SelectedSlot));   // selected_slot: varint
        bw.WriteUInt8(WindowID);                                    // window_id: i8
        bw.WriteBool(SelectSlot);                                   // select_slot: bool
        return bw.vect();
    }

    // 入站解析：packet 已去掉包头，线格式 3 字节（实测 00 00 01）。
    void Deserializ(const std::vector<unsigned char>& pack) override
    {
        BinaryReader br(pack.data(), pack.size(), BinaryReader::borrow);
        SelectedSlot = static_cast<int>(br.ReadVarUInt());
        WindowID     = br.ReadUInt8();
        SelectSlot   = br.ReadUInt8() != 0;
    }

    int     SelectedSlot = 0;     // 0..8
    uint8_t WindowID     = 0;     // 0 = inventory（玩家自身快捷栏）
    bool    SelectSlot   = true;
};
