#pragma once
#include "BinaryWriter.h"
#include "CommandBlockUpdate.h"   // BlockPos

// 发包侧共用的小型线格式写入 helper，与 ProtocolRead.h 成对（那边是收包侧）。
//
// 命名口径与 minecraft-data 1.21.120 一致：
//   BlockCoordinates -> x: zigzag32, y: varint(无符号), z: zigzag32
//   注意 BlockCoordinates ≠ UBlockPos：后者的 y 也是 zigzag32，且常用于「尺寸/偏移」类字段。
namespace pkt_io {

    // BlockCoordinates（方块坐标）：x zigzag32 / y varuint / z zigzag32。
    // 与 ReadBlockPos 严格互逆 —— 两侧必须同源，否则坐标会静默漂移。
    static inline void WriteBlockPos(BinaryWriter& bw, const BlockPos& p) {
        bw.WriteVarInt32(p.x);
        bw.WriteVarUInt(static_cast<uint32_t>(p.y));
        bw.WriteVarInt32(p.z);
    }

}
