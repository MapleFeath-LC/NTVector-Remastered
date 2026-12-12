// AddPlayer(12) 包尾「网易扩展字段」解析（DeviceID / BuildPlatform）。
//
// 契约来源：neomega-core minecraft/protocol/packet/add_player.go:78-93 的 Marshal 顺序：
//   UUID, String(Username), Varuint64(EntityRuntimeID), String(PlatformChatID),
//   Vec3f(Position), Vec3f(Velocity), Float32(Pitch), Float32(Yaw), Float32(HeadYaw),
//   ItemInstance(HeldItem), Varint32(GameType),
//   EntityMetadata, EntityProperties, AbilityData, Slice<EntityLink>,
// ⚠ 为什么单列一个文件：官方 minecraft-data 的 `packet_add_player` **没有** DeviceID /
// （完整设计说明见 _comment_backup 下同名文件）
#pragma once
#include <cstdint>
#include <cstring>
#include <string>
#include "EntityMetadata.h"      // EntityDataType* 类型表
#include "NetworkNbtReader.h"    // CompoundTag 元数据
#include "SubChunkClient.h"      // SubChunkClient::Reader 原语

namespace add_player_tail {

// 计数上限：畸形包声称 0xFFFFFFFF 个条目时，若照数循环会空转数十亿次。
// 每个条目至少 1 字节，故「条目数 > 剩余字节数」必然是畸形包。
inline bool sane_count(const SubChunkClient::Reader& r, uint64_t count) {
    return count <= (uint64_t)(r.n - r.off);
}

// varuint32 长度前缀 + 原始字节（协议 string）。
inline bool ReadString(SubChunkClient::Reader& r, std::string& out) {
    uint64_t n = 0;
    if (!r.varint_checked(n)) return false;
    if (!r.avail64(n)) return false;
    out.assign(reinterpret_cast<const char*>(r.p) + r.off, static_cast<size_t>(n));
    r.skip(static_cast<size_t>(n));
    return true;
}

// 定长 int32（小端）。gophertunnel 的 io.Int32 是定长，**不是** varint。
inline bool ReadInt32LE(SubChunkClient::Reader& r, int32_t& out) {
    if (!r.avail(4)) return false;
    uint32_t v = r.u32le();
    std::memcpy(&out, &v, 4);
    return true;
}

// EntityMetadata：varuint32 计数 × { varuint32 key; varuint32 type; <value> }。
// value 的宽度由 type 决定；未知 type 无法确定宽度 ⇒ 必须整体放弃（否则后续全错位）。
inline bool SkipEntityMetadataValue(SubChunkClient::Reader& r, uint32_t type) {
    switch (type) {
    case EntityDataTypeByte:
        if (!r.avail(1)) return false;
        r.skip(1);
        return true;
    case EntityDataTypeInt16:
        if (!r.avail(2)) return false;
        r.skip(2);
        return true;
    case EntityDataTypeInt32:
    case EntityDataTypeInt64: {
        uint64_t v = 0;
        return r.varint_checked(v);          // zigzag varint
    }
    case EntityDataTypeFloat32:
        if (!r.avail(4)) return false;
        r.skip(4);
        return true;
    case EntityDataTypeString: {
        std::string s;
        return ReadString(r, s);
    }
    case EntityDataTypeCompoundTag: {
        Json::Value v;
        // 复合标签解析失败时必须把失败上抛：原写法无条件返回 true，
        // 会让调用方把已错位的游标当作"整条尾部解析成功"继续读。
        return NetworkNbt::ReadCompound(r, v);
    }
    case EntityDataTypeBlockPos: {
        uint64_t t = 0;
        return r.varint_checked(t) && r.varint_checked(t) && r.varint_checked(t);
    }
    case EntityDataTypeVec3:
        if (!r.avail(12)) return false;
        r.skip(12);
        return true;
    default:
        return false;                        // 未知类型：宽度不可知
    }
}

inline bool SkipEntityMetadata(SubChunkClient::Reader& r) {
    uint64_t count = 0;
    if (!r.varint_checked(count)) return false;
    if (!sane_count(r, count)) return false;
    for (uint64_t i = 0; i < count; i++) {
        uint64_t key = 0, type = 0;
        if (!r.varint_checked(key)) return false;
        if (!r.varint_checked(type)) return false;
        if (!SkipEntityMetadataValue(r, static_cast<uint32_t>(type))) return false;
    }
    return true;
}

// EntityProperties = Slice<IntegerProperty> + Slice<FloatProperty>：
//   varuint32 n × { varuint32 index; varint32(zigzag) value }
//   varuint32 n × { varuint32 index; float32 value }
inline bool SkipEntityProperties(SubChunkClient::Reader& r) {
    uint64_t n = 0;
    if (!r.varint_checked(n)) return false;
    if (!sane_count(r, n)) return false;
    for (uint64_t i = 0; i < n; i++) {
        uint64_t t = 0;
        if (!r.varint_checked(t)) return false;   // index
        if (!r.varint_checked(t)) return false;   // value (zigzag32)
    }
    if (!r.varint_checked(n)) return false;
    if (!sane_count(r, n)) return false;
    for (uint64_t i = 0; i < n; i++) {
        uint64_t t = 0;
        if (!r.varint_checked(t)) return false;   // index
        if (!r.avail(4)) return false;
        r.skip(4);                                // value (float32 LE)
    }
    return true;
}

// AbilityData：int64(定长, EntityUniqueID) + u8(PlayerPermissions) + u8(CommandPermissions)
//   + SliceUint8Length<AbilityLayer>
// AbilityLayer：u16(Type) + u32(Abilities) + u32(Values) + f32(FlySpeed) + f32(WalkSpeed)
inline bool SkipAbilityData(SubChunkClient::Reader& r) {
    if (!r.avail(8 + 1 + 1)) return false;
    r.skip(8);                                   // EntityUniqueID: int64 定长
    r.skip(1);                                   // PlayerPermissions: u8
    r.skip(1);                                   // CommandPermissions: u8
    uint64_t layers = 0;
    if (!r.varint_checked(layers)) return false;
    if (!sane_count(r, layers)) return false;
    if (layers > (uint64_t)(r.n - r.off) / 16) return false;   // 每层 16 字节
    for (uint64_t i = 0; i < layers; i++) {
        if (!r.avail(16)) return false;
        r.skip(16);                              // u16 + u32 + u32 + f32 + f32 = 16
    }
    return true;
}

// EntityLinks：varuint32 计数 × EntityLink
// EntityLink：varint64(zigzag, RiddenUniqueID) + varint64(zigzag, RiderUniqueID)
//   + u8(Type) + bool(Immediate) + bool(RiderInitiated)
inline bool SkipEntityLinks(SubChunkClient::Reader& r) {
    uint64_t count = 0;
    if (!r.varint_checked(count)) return false;
    if (!sane_count(r, count)) return false;
    for (uint64_t i = 0; i < count; i++) {
        uint64_t t = 0;
        if (!r.varint_checked(t)) return false;  // RiddenEntityUniqueID
        if (!r.varint_checked(t)) return false;  // RiderEntityUniqueID
        if (!r.avail(1 + 1 + 1)) return false;   // Type(u8) + 2×bool
        r.skip(3);
    }
    return true;
}

// 从「gamemode 之后」的位置续读，取回 DeviceID / BuildPlatform。
// 返回 false 表示尾部结构不完整（截断包）—— 调用方应保持字段默认值而不是用垃圾。
inline bool Parse(const SubChunkClient::Reader& view, std::string& deviceId, int32_t& buildPlatform) {
    SubChunkClient::Reader r = view;
    if (!SkipEntityMetadata(r)) return false;
    if (!SkipEntityProperties(r)) return false;
    if (!SkipAbilityData(r)) return false;
    if (!SkipEntityLinks(r)) return false;
    if (!ReadString(r, deviceId)) return false;
    return ReadInt32LE(r, buildPlatform);
}

}  // namespace add_player_tail
