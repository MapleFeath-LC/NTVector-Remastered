#pragma once
#include "PacketBase.h"
#include <cstdint>
#include <vector>

// PlayerToggleCrafterSlotRequest(306)：合成器（Crafter）槽位开关（客户端 -> 服务端）。
//
// ⚠⚠ 三个坐标是 **io.Int32（定长小端）**，不是 varint —— 这是本工程里少见的非 varint 坐标包。
//   按其它包的写法用 WriteVarInt32 会在坐标 ≥ 64 时立刻错位（varint 只有 1~2 字节，
//   而服务端要读满 4 字节）⇒ 整包错位、通常直接断开。判据：上游 Marshal 用的是 `io.Int32`，
// ⚠ 编号 306 的含义：1.21.120 的 mcpe_packet 表里 306 = toggle_crafter_slot_request。
//   服务端只认本包，不认直接写 NBT ⇒ 写禁用槽位必须走它，然后靠 M47 回读校验。
// （完整说明见 _comment_backup 同名文件）
class PlayerToggleCrafterSlotRequest : public PacketBase
{
public:
    uint32_t ID() const override;
    std::vector<unsigned char> Serializ() override;

    int32_t PosX = 0;
    int32_t PosY = 0;
    int32_t PosZ = 0;
    uint8_t Slot = 0;          // 0..8
    bool    Disabled = true;
};
