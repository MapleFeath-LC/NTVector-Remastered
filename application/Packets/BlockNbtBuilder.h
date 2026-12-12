#pragma once
#include "NBT/Tag.h"
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

// BlockNbtBuilder —— 「方块 NBT 写入器」的构造层（M48，对应 FFM 十类方块的 NBT 拼装）。
//
//   （`disabled_slots` 是 Short 位掩码，写成 Int 直接读错位或整包被拒）。
//   所以必须有一张「方块实体 id → 字段名 → NBT 类型」的表。
namespace blocknbt {

// 方块 NBT 类别（与 FFM mapping.SupportNBTBlockType* 一一对应）
enum class Kind : uint8_t {
    Unknown = 0,
    CommandBlock,
    Container,
    Sign,
    Frame,
    StructureBlock,
    Banner,
    Lectern,
    Jukebox,
    BrewingStand,
    Crafter,
};

// NBT 标量类型（只描述标量；JSON 的 array/object 走通用规则 → List / Compound）
enum class FieldType : uint8_t {
    Byte,
    Short,
    Int,
    Int64,
    Float,
    Double,
    String,
};

struct FieldSpec
{
    const char* Name;
    FieldType   Type;
};

// 方块名 → 类别。接受带或不带 "minecraft:" 前缀、大小写不敏感。
// 未收录的方块返回 Kind::Unknown（调用方据此决定是「原样写」还是「拒绝」）。
Kind KindOf(std::string_view blockName);

// 方块名 → 方块实体 id（如 minecraft:chain_command_block → "CommandBlock"）。
// 未收录返回 nullptr。**大小写敏感**：id 是服务端比对的字面量（M47 的回读校验就比对 `id=="CommandBlock"`）。
const char* BlockEntityIdOf(std::string_view blockName);

const char* KindName(Kind kind);

// 类别 → 该方块名是否属于「需要特殊 NBT 处理」的方块（对应 FFM NBTBlockIsSupported）。
bool IsSupportedBlock(std::string_view blockName);

// 该方块实体 id 的字段表（nullptr 表示无字段级 schema，走通用推断）。
// 注意：表里**不含**通用字段 isMovable/CustomName/UserCustomData —— 那三个由 BuildFromJson 无条件补默认值。
const FieldSpec* FieldsOfEntityId(std::string_view entityId, size_t& count);

// JSON → nbt::Tag。
//
bool BuildFromJson(std::string_view blockName, const std::string& json,
                   nbt::Tag& out, std::string& error);

// 通用路径：不认方块名、不注入 id、不补通用三字段 —— 纯粹把 JSON 按自然类型转成 nbt::Tag。
// 用于「写任意方块实体 NBT」（调用方自己保证键名与定型正确，仍可用 `__t` 显式标注）。
bool BuildFromJsonRaw(const std::string& json, nbt::Tag& out, std::string& error);

} // namespace blocknbt
