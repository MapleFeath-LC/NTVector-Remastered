// SetActorData(39)：实体元数据下发（服务端 -> 客户端）。
//
// ⚠ 未知 type 无法确定宽度 ⇒ 整包放弃（否则后续字段全错位，且不会报错）。
#pragma once
#include "EntityMetadata.h"
#include "NBT/Tag.h"            // nbt::Tag（SetCompound 的入参）
#include "NetworkNbtReader.h"   // Json::Value（CompoundTag 元数据的解析结果）
#include "PacketBase.h"
#include "ProtocolRead.h"       // BlockPos + pkt_io::ReadBlockPos
#include <cstdint>
#include <map>
#include <string>
#include <vector>

// 一条实体元数据值。type 决定哪个字段有效：
//   Byte/Int16/Int32/Int64 -> i      Float32 -> f      String -> s
//   Vec3 -> v3                        BlockPos -> pos   CompoundTag -> nbt (+raw)
struct ActorDataValue {
    uint32_t type = 0;
    int64_t i = 0;
    float f = 0.0f;
    std::string s;
    Vec3 v3{};
    BlockPos pos{};
    Json::Value nbt;              // CompoundTag 的解析结果（type == EntityDataTypeCompoundTag）
    std::vector<uint8_t> raw;     // CompoundTag 的原始字节，供 Serializ 无损回写
};

// protocol.EntityProperties（neomega entity_properties.go）
struct IntegerProperty {
    uint32_t index = 0;
    int32_t value = 0;
};

struct FloatProperty {
    uint32_t index = 0;
    float value = 0.0f;
};

struct ActorProperties {
    std::vector<IntegerProperty> integers;
    std::vector<FloatProperty> floats;
    bool empty() const { return integers.empty() && floats.empty(); }
};

class SetActorData : public PacketBase
{
public:
    uint32_t ID() const override
    {
        return IDSetActorData;
    }

    void Deserializ(const std::vector<unsigned char>& pack) override;
    std::vector<unsigned char> Serializ() override;

    // ---- 访问器（与 neomega EntityMetadata.Flag / SetFlag 同口径）----
    const ActorDataValue* Find(uint32_t key) const;
    bool Has(uint32_t key) const { return Find(key) != nullptr; }

    // 位查询：key=EntityDataKeyFlags 时 bit 取 EntityDataFlag*；
    // PlayerFlags(26) 在参考实现里是 byte 宽位域，其余键是 int64 宽位域。
    // 返回 false 的条件统一为「键不存在 或 该位为 0」，调用方无需区分。
    bool Flag(uint32_t key, uint32_t bit) const;
    // 位置位/清位；键不存在时按 key 的宽度创建默认值（PlayerFlags -> Byte，其余 -> Int64）。
    void SetFlag(uint32_t key, uint32_t bit, bool on);

    // 写入/覆盖一条元数据（类型由 value.type 决定）。
    void Set(uint32_t key, ActorDataValue value) { Metadata[key] = std::move(value); }

    // 新建/覆盖一条 CompoundTag 元数据：用 nbt::Write 编码出 raw，使 Serializ 能原样发出。
    // 元数据的 compound 与方块实体 NBT 一样是**空根名**（见 BlockActorData.h 的实证注释）。
    // 编码失败返回 false 并把原因写入 error —— 不允许「静默写不进去」。
    bool SetCompound(uint32_t key, const nbt::Tag& tag, std::string& error);

    uint64_t EntityRuntimeID = 0;
    std::map<uint32_t, ActorDataValue> Metadata;
    ActorProperties Properties;
    uint64_t Tick = 0;

    // 解析结果：收包路径不抛异常，失败只留原因串（与 BlockActorData 同风格）。
    std::string Error;
    bool Parsed = false;
};
