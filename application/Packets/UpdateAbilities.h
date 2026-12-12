#pragma once
#include "PacketBase.h"
struct AbilityLayer {
    uint16_t Type = 0;
    uint32_t Abilities = 0;
    uint32_t Values = 0;
    float FlySpeed = 0.05f;
    float VerticalFlySpeed = 1.0f;
    float WalkSpeed = 0.1f;
    std::vector<unsigned char> Serializ(BinaryWriter& bw) {
        bw.WriteVarUInt(static_cast<unsigned int>(Type));
        bw.WriteVarUInt32(Abilities);
        bw.WriteVarUInt32(Values);
        bw.WriteFloat(FlySpeed);
        bw.WriteFloat(VerticalFlySpeed);
        bw.WriteFloat(WalkSpeed);
        return {};
    }
};
class UpdateAbilities : public PacketBase {
public:
    uint32_t ID() const override { return IDUpdateAbilities; }
    std::vector<unsigned char> Serializ() override {
        BinaryWriter bw(64);
        // 包头是 varint。IDUpdateAbilities = 187 >= 128 ⇒ 必须编码成 2 字节（BB 01）。
        // 写成 WriteUInt8(ID()) 只发 1 字节 0xBB，其续位为 1，服务端会把包体首字节
        // 并进 id ⇒ 整包错位 → bad_packet 断线。与 TickSync / PlayerAuthInput 一致。
        bw.WriteVarUInt32(ID());
        // entity_unique_id 协议类型是 li64（定长 8 字节小端），**不是** zigzag varint。
        // 原实现写 WriteVarInt64（zigzag 变长）会让服务端从错误偏移继续解析。
        bw.WriteInt64(EntityUniqueID);
        bw.WriteUInt8(PlayerPermissions);
        bw.WriteUInt8(CommandPermissions);
        bw.WriteVarUInt(static_cast<unsigned int>(Layers.size()));
        for (auto& layer : Layers) {
            layer.Serializ(bw);
        }
        return bw.vect();
    }
    int64_t EntityUniqueID = 0;
    uint8_t PlayerPermissions = 0;
    uint8_t CommandPermissions = 0;
    std::vector<AbilityLayer> Layers;
};
