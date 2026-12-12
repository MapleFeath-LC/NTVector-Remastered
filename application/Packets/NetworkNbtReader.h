// 网络小端 NBT（Bedrock NetworkLittleEndian）-> Json::Value。
//
// 契约来源：flowers-for-machines core/minecraft/protocol/reader.go 的 NBT 读取路径
// （packet 内 NBT 一律 nbt.NetworkLittleEndian）：数值走 zigzag varint、长度前缀走
// unsigned varint、复合标签以 TAG_End(0) 收尾。
//
// AddPlayerTail（EntityProperties / CompoundTag 分支）需要同一套逻辑；两处各写一遍会在
// 后续协议调整时漂移，故提取为单一来源。header-only（inline）以免动构建文件列表。
#pragma once
#include <cstdint>
#include <cstring>
#include <string>
#include <json/json.h>
#include "SubChunkClient.h"   // 复用 SubChunkClient::Reader（小端 + 变长 + 边界检查原语）

namespace NetworkNbt {

// 递归深度上限：恶意/损坏数据可在 1MiB 解压上限内构造数万层嵌套
//（每层最小仅 2 字节），无限制递归会耗尽栈空间致进程崩溃。
// 口径对标 PhoenixBuilder nbt maximumNestingDepth(512)，此处取与工程内
// nbt::NbtIo 一致的 64（正常游戏数据远低于此）。
constexpr uint32_t kMaxNbtDepth = 64;

// 读一个带类型标签的 NBT 值（tag 为已读出的类型字节）。失败返回 false 且 out 未定义。
inline bool ReadValue(SubChunkClient::Reader& r, uint8_t tag, Json::Value& out,
                      uint32_t depth = 0);

// 读一个复合标签的**内容**（不含 root 类型字节与 root 名称）。
// 仅当遇到 TAG_End 正常闭合时返回 true；数据耗尽/字段错误/深度超限时
// 返回 false 且 out 为可能不完整的结果，调用方必须丢弃，不得采信。
inline bool ReadCompound(SubChunkClient::Reader& r, Json::Value& out,
                         uint32_t depth = 0);

inline bool ReadValue(SubChunkClient::Reader& r, uint8_t tag, Json::Value& out,
                      uint32_t depth) {
    if (!r.avail(1)) return false;
    switch (tag) {
        case 1: {  // byte
            out = (int)(int8_t)r.u8(); return true;
        }
        case 2: {  // short
            // NetworkLittleEndian：数值一律小端。用 memcpy 直取是本主机字节序，
            // 大端目标上会把 TAG_Short 读成字节反转的值。
            if (!r.avail(2)) return false;
            const uint16_t u = static_cast<uint16_t>(r.p[r.off])
                             | static_cast<uint16_t>(static_cast<uint16_t>(r.p[r.off + 1]) << 8);
            r.skip(2); out = (int)static_cast<int16_t>(u); return true;
        }
        case 3:  // int (zigzag varint)
        case 4: {  // long (zigzag varint)
            // 0 也是合法值，必须用 varint_checked：截断/耗尽时 varint() 会静默返回 0，
            // 原实现把畸形 NBT 当成 TAG_INT 0。
            uint64_t raw = 0;
            if (!r.varint_checked(raw)) return false;
            out = (Json::Int64)SubChunkClient::zigzagv(raw); return true;
        }
        case 5: {  // float
            // 先按小端取 IEEE-754 位模式，再 memcpy 做位重解释（不能数值强转）。
            if (!r.avail(4)) return false;
            const uint32_t bits = r.u32le();   // u32le 自带越界保护并推进 off
            float f; std::memcpy(&f, &bits, sizeof(f)); out = (double)f; return true;
        }
        case 6: {  // double
            // 两个 32 位字分两次读：把两次 u32le() 写在同一个表达式里会因求值顺序
            // 未指定而读到错误的半字（且 C++ 对未序列化的副作用是 UB）。
            if (!r.avail(8)) return false;
            const uint64_t lo = r.u32le();
            const uint64_t hi = r.u32le();
            const uint64_t bits = lo | (hi << 32);
            double d; std::memcpy(&d, &bits, sizeof(d)); out = d; return true;
        }
        case 7: {  // byte array
            uint64_t n = r.varint(); if (!r.avail64(n)) return false;
            Json::Value arr(Json::arrayValue);
            for (uint64_t i = 0; i < n; i++) arr.append((int)(int8_t)r.u8());
            out = arr; return true;
        }
        case 8: {  // string
            uint64_t n = r.varint(); if (!r.avail64(n)) return false;
            out = std::string((const char*)r.p + r.off, (size_t)n); r.skip((size_t)n); return true;
        }
        case 9: {  // list
            if (depth >= kMaxNbtDepth) return false;
            if (!r.avail(1)) return false;
            uint8_t elem = r.u8(); uint64_t n = r.varint();
            Json::Value arr(Json::arrayValue);
            for (uint64_t i = 0; i < n; i++) {
                Json::Value v;
                if (!ReadValue(r, elem, v, depth + 1)) return false;
                arr.append(v);
            }
            out = arr; return true;
        }
        case 10: {  // compound
            if (depth >= kMaxNbtDepth) return false;
            return ReadCompound(r, out, depth + 1);
        }
        case 11:  // int array
        case 12: {  // long array
            uint64_t n = 0;
            if (!r.varint_checked(n)) return false;
            Json::Value arr(Json::arrayValue);
            for (uint64_t i = 0; i < n; i++) {
                // 每个元素至少占 1 字节：先确认还有数据，避免 varint() 在 EOF 处
                // 不推进指针导致死循环（n 来自不可信数据，可任意大）。
                uint64_t raw = 0;
                if (!r.varint_checked(raw)) return false;
                arr.append((Json::Int64)SubChunkClient::zigzagv(raw));
            }
            out = arr; return true;
        }
        default:
            return false;
    }
}

inline bool ReadCompound(SubChunkClient::Reader& r, Json::Value& out,
                         uint32_t depth) {
    out = Json::Value(Json::objectValue);
    if (depth > kMaxNbtDepth) return false;
    while (r.avail(1)) {
        uint8_t tag = r.u8();
        if (tag == 0) return true;  // TAG_End：正常闭合
        uint64_t nlen = r.varint();
        if (!r.avail64(nlen)) return false;
        std::string name((const char*)r.p + r.off, (size_t)nlen); r.skip((size_t)nlen);
        Json::Value v;
        if (!ReadValue(r, tag, v, depth)) return false;
        out[name] = v;
    }
    return false;  // 数据耗尽仍未遇 TAG_End：载荷被截断
}

}  // namespace NetworkNbt
