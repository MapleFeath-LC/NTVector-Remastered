#pragma once
#include "BinaryReader.h"
#include "BinaryWriter.h"
#include "CommandBlockUpdate.h"   // BlockPos
#include <string>

// 收包侧共用的小型线格式读取 helper，对应 minecraft-data 1.21.120：
//   zigzag32 / zigzag64 -> 有符号 zigzag varint
//   varint              -> 纯无符号 LEB128
//   BlockCoordinates    -> x: zigzag32, y: varint, z: zigzag32
// 注：BinaryReader::ReadVarInt() 只做 varint 累加、不解 zigzag，故有符号字段在此显式解码。
namespace pkt_io {

    static inline int32_t ReadZigZag32(BinaryReader& br) {
        // 复用 BinaryReader 的 avail 有界实现：越界/截断时返回 0 且不推进指针
        return static_cast<int32_t>(br.ReadZigZag32());
    }

    static inline int64_t ReadZigZag64(BinaryReader& br) {
        return static_cast<int64_t>(br.ReadZigZag64());
    }

    // BlockCoordinates: x zigzag32, y varint (unsigned), z zigzag32
    static inline BlockPos ReadBlockPos(BinaryReader& br) {
        BlockPos p;
        p.x = ReadZigZag32(br);
        p.y = static_cast<int32_t>(br.ReadVarUInt());
        p.z = ReadZigZag32(br);
        return p;
    }

}
