#pragma once
#include "PacketBase.h"
#include <string>
#include <vector>

// 线格式（gophertunnel update_attributes.go + attribute.go）：
//   Varuint64(EntityRuntimeID)；Slice(Attributes)（计数 Varuint32）；Varuint64(Tick)
// 每个 Attribute：Float32(Min/Max/Value) Float32(DefaultMin/DefaultMax/Default)
//   String(Name) Slice(Modifiers)（计数 Varuint32）
// 公开形态保留 (name -> Value) 供 onUpdateAttributes 使用。
class UpdateAttributes : public PacketBase {
public:
    uint32_t ID() const override { return IDUpdateAttributes; }
    void Deserializ(const std::vector<unsigned char>& pack) override;
    std::vector<unsigned char> Serializ() override;
    int64_t EntityUniqueID = 0;
    // 属性名 -> 当前值（Attribute.Value，第 3 个 f32）
    std::vector<std::pair<std::string, double>> Attributes;
    int64_t Tick = 0;
};
