#include "MobEffect.h"

// 字段顺序 / 编码见 MobEffect.h 顶部注释（与 gophertunnel mob_effect.go 一致）。
void MobEffect::Deserializ(const std::vector<unsigned char>& pack) {
    BinaryReader br(pack.data(), pack.size(), BinaryReader::borrow);
    EntityRuntimeID = br.ReadVarUInt64();
    Operation = br.ReadUInt8();
    EffectType = static_cast<int32_t>(br.ReadZigZag32());
    Amplifier = static_cast<int32_t>(br.ReadZigZag32());
    br.ReadBool(Particles);
    Duration = static_cast<int32_t>(br.ReadZigZag32());
    Tick = br.ReadVarUInt64();
}

std::vector<unsigned char> MobEffect::Serializ() {
    BinaryWriter bw(50);
    bw.WriteVarUInt32(ID());
    bw.WriteVarUInt64(EntityRuntimeID);
    bw.WriteUInt8(Operation);
    bw.WriteVarInt(EffectType);
    bw.WriteVarInt(Amplifier);
    bw.WriteBool(Particles);
    bw.WriteVarInt(Duration);
    bw.WriteVarUInt64(Tick);
    return bw.vect();
}
