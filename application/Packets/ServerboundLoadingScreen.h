#pragma once
#include "PacketBase.h"
#include <string>

// ServerboundLoadingScreen（包 ID 312，客户端 -> 服务端）
//
// 1392-1412）：自 nemc 1.21.50 起，客户端必须在开始加载世界时发 Start、在进服收尾时发 End，
// 否则服务端会把该连接上的所有机器人动作（点方块/点空气/开容器…）全部拦住 —— 即使玩家认证
// ⚠⚠ 加载屏是一个**状态机**：只有三条路径可以发，且 start 必须在 end 之前 ——
//   凡是「没有 start 的 end」，服务端一律按 unexpected_packet 断线。实服已踩过一次：
// ⚠ 两处线格式陷阱（均已在本文件修正）：
//   1. type 是 zigzag32 而不是 u8。值 1 必须编成 0x02；原实现 WriteUInt8(1) 送出的 0x01
class ServerboundLoadingScreen : public PacketBase {
public:
    enum LoadingScreenType : int32_t {
        LoadingScreenTypeUnknown = 0,
        LoadingScreenTypeStart   = 1,
        LoadingScreenTypeEnd     = 2,
    };

    uint32_t ID() const override { return IDServerboundLoadingScreen; }
    void Deserializ(const std::vector<unsigned char>& pack) override;
    std::vector<unsigned char> Serializ() override;

    int32_t Type = LoadingScreenTypeUnknown;
    // 出站：只有**维度切换回执**（onChangeDimension）会带，值取自 ChangeDimension 的可选段。
    // 进服的 start/end 两处不带（false ⇒ 线上写一个 0x00）；读侧则必须吃掉该可选段。
    bool HasLoadingScreenID = false;
    uint32_t LoadingScreenID = 0;
};
