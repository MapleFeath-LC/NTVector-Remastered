#pragma once
#include "PacketBase.h"

// SetLocalPlayerAsInitialised（包 ID 113，**客户端 -> 服务端**）
//
// ⚠ 原实现 Serializ 只写了包头、没有字段：该包一旦被启用就是畸形包（服务端会按缺字段处理，
class SetLocalPlayerAsInitialised : public PacketBase {
public:
    uint32_t ID() const override { return IDSetLocalPlayerAsInitialised; }

    void Deserializ(const std::vector<unsigned char>& pack) override {
        BinaryReader br(pack.data(), pack.size(), BinaryReader::borrow);
        EntityRuntimeID = br.ReadVarUInt64();   // varint64 = 纯 LEB128
    }

    std::vector<unsigned char> Serializ() override {
        BinaryWriter bw(12);
        bw.WriteVarUInt32(ID());
        bw.WriteVarUInt64(EntityRuntimeID);
        return bw.vect();
    }

    // 与 LocalPlayer::EntityRuntimeID（__int64）同源，写出时按无符号 varint64 编码。
    uint64_t EntityRuntimeID = 0;
};
