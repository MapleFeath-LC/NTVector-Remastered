// SetHealth(42) / UpdatePlayerGameType(151) / TickSync(23) 的**纯解析**（无副作用、无 NeoLib 依赖）。
//
// 契约来源（逐字段对齐，非推测）：
//   SetHealth            flowers-for-machines core/minecraft/protocol/packet/set_health.go
//                          type SetHealth struct { Health int32 }  ->  io.Varint32(&pk.Health)
//   UpdatePlayerGameType flowers-for-machines .../update_player_game_type.go
//                          { GameType int32; PlayerUniqueID int64; Tick uint64 }
// （完整设计说明见 _comment_backup 下同名文件）
#pragma once
#include <cstdint>
#include <cstring>
#include <vector>
#include "SubChunkClient.h"   // SubChunkClient::Reader（小端 + varint + 边界原语）

namespace ClientState {

struct SetHealth {
    int32_t Health = 0;
};

struct UpdatePlayerGameType {
    int32_t GameType       = 0;
    int64_t PlayerUniqueID = 0;
    uint64_t Tick          = 0;
};

struct TickSync {
    int64_t ClientRequestTick   = 0;
    int64_t ServerReceptionTick = 0;
};

// Reader::varint() 在 EOF 时返回 0 且不推进（既有契约）；而这里 0 是合法值，
// 截断包会被当成「值为 0 的合法字段」静默收下。故一律走 Reader::varint_checked：
// 它除了确认有字节可读，还要求结尾字节的高位为 0（即 varint 真正终止）。
inline bool read_varint_checked(SubChunkClient::Reader& r, uint64_t& out) {
    return r.varint_checked(out);
}

// 全部解析函数：成功返回 true（out 已填好）；字段缺失/截断返回 false 且 out 保持默认值。
// 不抛异常、不读越界 —— 载荷来自服务端，属不可信输入。

inline bool ParseSetHealth(const std::vector<uint8_t>& data, SetHealth& out) {
    SubChunkClient::Reader r(data);
    uint64_t raw = 0;
    if (!read_varint_checked(r, raw)) return false;
    out.Health = static_cast<int32_t>(SubChunkClient::zigzagv(raw));
    return true;
}

inline bool ParseUpdatePlayerGameType(const std::vector<uint8_t>& data, UpdatePlayerGameType& out) {
    SubChunkClient::Reader r(data);
    uint64_t raw = 0;
    if (!read_varint_checked(r, raw)) return false;   // GameType
    out.GameType = static_cast<int32_t>(SubChunkClient::zigzagv(raw));
    if (!read_varint_checked(r, raw)) return false;   // PlayerUniqueID
    out.PlayerUniqueID = SubChunkClient::zigzagv(raw);
    if (!read_varint_checked(r, raw)) return false;   // Tick
    out.Tick = raw;
    return true;
}

// 显式按小端拼装，不依赖 memcpy 的「主机就是小端」假设（大端主机上原写法会读反）。
inline int64_t ReadInt64LE(const uint8_t* p) {
    uint64_t v = 0;
    for (int i = 7; i >= 0; --i) v = (v << 8) | static_cast<uint64_t>(p[i]);
    return static_cast<int64_t>(v);
}

// TickSync 两个字段是**定长** int64le，长度不足 16 必须判失败：Reader::u8() 无内置边界
// 检查（只靠 avail 保证），若直接 u8() 循环会越界读。
inline bool ParseTickSync(const std::vector<uint8_t>& data, TickSync& out) {
    if (data.size() < 16) return false;
    out.ClientRequestTick   = ReadInt64LE(data.data());
    out.ServerReceptionTick = ReadInt64LE(data.data() + 8);
    return true;
}

}  // namespace ClientState
