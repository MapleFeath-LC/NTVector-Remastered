#pragma once
#include "BinaryWriter.h"
#include "CommandBlockUpdate.h"   // BlockPos
#include "ProtocolRead.h"
#include <cstdint>
#include <string>

// StructureSettings：结构模板的导出/导入设置块，**14 个字段的顺序即线格式顺序**。
//
// ⚠ 抽成共享结构的理由：这段字段顺序「错一个就整包错位、且服务端通常直接断开而不是报错」，
struct StructureSettings
{
    std::string PaletteName            = "default";
    bool        IgnoreEntities         = true;
    bool        IgnoreBlocks           = false;
    bool        AllowNonTickingChunks  = false;
    BlockPos    Size{0, 0, 0};
    BlockPos    Offset{0, 0, 0};
    // 线格式为 **zigzag64**（不是 varuint64）—— 用 WriteVarInt64
    int64_t     LastEditingPlayerUniqueID = 0;
    uint8_t     Rotation          = 0;
    uint8_t     Mirror            = 0;
    uint8_t     AnimationMode     = 0;
    float       AnimationDuration = 0.0f;
    // 上游三处实现（neomega area_request.go / FFM simple_structure_getter.go /
    // FFM structure_block.go）都取「100 == 不随机抹除」。协议文档写「通常为 1」，
    // 两者不冲突：Integrity 是百分比。
    float       Integrity         = 100.0f;
    uint32_t    Seed              = 0;
    Vec3        Pivot{0.0f, 0.0f, 0.0f};
};

// 编码逐项对照（WriteX 名与实际编码在本工程**不对称**，容易写错）：
//   WriteStringUTF -> varint 长度前缀 + UTF-8 字节
//   WriteBool      -> 1 字节
//   WriteUBlockPos -> x: WriteVarInt(zigzag32) / y: WriteVarUInt(LEB128) / z: WriteVarInt(zigzag32)
//   WriteVarInt64  -> zigzag64
//   WriteUInt8     -> 1 字节（Rotation / Mirror / AnimationMode）
//   WriteFloat     -> 小端 f32
//   WriteUInt32    -> 小端 u32
//   WriteVec3      -> 3 × 小端 f32
inline void WriteStructureSettings(BinaryWriter& bw, const StructureSettings& s)
{
    bw.WriteStringUTF(s.PaletteName);
    bw.WriteBool(s.IgnoreEntities);
    bw.WriteBool(s.IgnoreBlocks);
    bw.WriteBool(s.AllowNonTickingChunks);
    // 注：Vec3d 的字段在 C++ 侧是 int（见 Crypto/BinaryWriter.h），此处按原字段直传，
    //     不能加 static_cast<double>（列表初始化里的 double→int 是收缩转换 ⇒ C2397）。
    bw.WriteUBlockPos(Vec3d{s.Size.x, s.Size.y, s.Size.z});
    bw.WriteUBlockPos(Vec3d{s.Offset.x, s.Offset.y, s.Offset.z});
    bw.WriteVarInt64(s.LastEditingPlayerUniqueID);   // zigzag64
    bw.WriteUInt8(s.Rotation);
    bw.WriteUInt8(s.Mirror);
    bw.WriteUInt8(s.AnimationMode);
    bw.WriteFloat(s.AnimationDuration);
    bw.WriteFloat(s.Integrity);
    bw.WriteUInt32(s.Seed);
    bw.WriteVec3(s.Pivot);
}
