#pragma once
#include "PacketBase.h"
#include <string>

// ChangeDimension（包 ID 61，服务端 -> 客户端）
//
// ⚠ 原实现的字段表是**另一套**：dimension 当 u8 读、position 按 3 × double 读 24 字节、
//   position 起全部错位，喂给 neolib 的是垃圾值。
//   修好它同时是「维度切换回执」的前提：回执必须把 loading_screen_id 原样送回服务端。
// 自 nemc 1.21.50 起，收到本包后客户端必须依次发
// 否则**后续的机器人动作会被服务端拦住**（与进服时缺少加载屏 start/end 是同一类问题）。
class ChangeDimension : public PacketBase {
public:
    uint32_t ID() const override { return IDChangeDimension; }
    void Deserializ(const std::vector<unsigned char>& pack) override;
    std::vector<unsigned char> Serializ() override;

    // 目标维度：0=主世界 1=下界 2=末地（枚举见 flowers-for-machines protocol.Dimension*）
    int32_t Dimension = 0;
    Vec3 Position = {};
    // 是否由「死亡后重生」触发
    bool Respawn = false;
    bool HasLoadingScreenID = false;
    uint32_t LoadingScreenID = 0;
};
