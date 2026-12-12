#include "UpdateAttributes.h"

// 字段顺序 / 编码见 UpdateAttributes.h 顶部注释（与 gophertunnel attribute.go 一致）。
void UpdateAttributes::Deserializ(const std::vector<unsigned char>& pack) {
    BinaryReader br(pack.data(), pack.size(), BinaryReader::borrow);
    EntityUniqueID = static_cast<int64_t>(br.ReadVarUInt64());

    uint32_t count = 0;
    br.ReadVarUInt32(count);
    if (count > 256) count = 256;              // 异常包防护

    Attributes.clear();
    Attributes.reserve(count);

    for (uint32_t i = 0; i < count; i++) {
        // Attribute: 6 个 f32 在前，Name 与 Modifiers 在后
        br.ReadFloat();                        // Min
        br.ReadFloat();                        // Max
        const float value = br.ReadFloat();    // Value —— 当前值
        br.ReadFloat();                        // DefaultMin
        br.ReadFloat();                        // DefaultMax
        br.ReadFloat();                        // Default

        std::string name;
        br.ReadStringUTF(name);

        uint32_t modCount = 0;
        br.ReadVarUInt32(modCount);
        if (modCount > 64) modCount = 64;
        for (uint32_t m = 0; m < modCount; m++) {
            // AttributeModifier: String(ID) String(Name) Float32(Amount)
            //                    Int32(Operation) Int32(Operand) Bool(Serializable)
            std::string modID, modName;
            br.ReadStringUTF(modID);
            br.ReadStringUTF(modName);
            br.ReadFloat();                    // Amount
            br.ReadUInt32();                   // Operation (li32)
            br.ReadUInt32();                   // Operand  (li32)
            br.ReadUInt8();                    // Serializable (bool)
        }

        Attributes.emplace_back(std::move(name), static_cast<double>(value));
    }

    Tick = static_cast<int64_t>(br.ReadVarUInt64());
}

std::vector<unsigned char> UpdateAttributes::Serializ() {
    BinaryWriter bw(128);
    bw.WriteVarUInt32(ID());
    bw.WriteVarUInt64(static_cast<uint64_t>(EntityUniqueID));
    bw.WriteVarUInt32(static_cast<uint32_t>(Attributes.size()));
    for (auto& attr : Attributes) {
        // 只有 (name, value) 时，把 6 个浮点都填成当前值是最合理的兜底
        const float v = static_cast<float>(attr.second);
        bw.WriteFloat(v);                      // Min
        bw.WriteFloat(v);                      // Max
        bw.WriteFloat(v);                      // Value
        bw.WriteFloat(v);                      // DefaultMin
        bw.WriteFloat(v);                      // DefaultMax
        bw.WriteFloat(v);                      // Default
        bw.WriteStringUTF(attr.first);         // Name
        bw.WriteVarUInt32(0);                  // Modifiers count
    }
    bw.WriteVarUInt64(static_cast<uint64_t>(Tick));
    return bw.vect();
}
