#pragma once
#include "PacketBase.h"

// SetTime（包 ID 10，服务端 -> 客户端）
//
// ⚠ 读侧必须用 ReadZigZag32()：BinaryReader::ReadVarInt32() 是**纯 LEB128**，
class SetTime : public PacketBase {
public:
    uint32_t ID() const override { return IDSetTime; }
    std::vector<unsigned char> Serializ() override {
        BinaryWriter bw(8);
        bw.WriteVarUInt32(ID());
        bw.WriteVarInt32(Time);
        return bw.vect();
    }
    void Deserializ(const std::vector<unsigned char>& pack) override;
    int32_t Time = 0;
};
