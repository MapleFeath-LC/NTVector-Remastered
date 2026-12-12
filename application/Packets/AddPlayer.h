#pragma once
#include "PacketBase.h"
class AddPlayer :
    public PacketBase
{
public:
    uint32_t ID() const override;
    void Deserializ(const std::vector<unsigned char>& pack) override;
    std::vector<unsigned char> Serializ() override;
    std::string uuid;
    std::string userName;
    uint64_t EntityRuntimeID = 0;
    std::string PlatformChatID;
    Vec3 Position{};
    Vec3 Velocity{};
    float Pitch = 0.0f;
    float Yaw = 0.0f;
    float HeadYaw = 0.0f;
    ItemInstance HeldItem{};
    int GameType = 0;
    // ---- 包尾的网易扩展字段（契约与跨过逻辑见 AddPlayerTail.h）----
    // 官方 minecraft-data 的 packet_add_player 里**没有**这两个；它们由网易在包尾追加，
    // 前面隔着 metadata / properties / ability / links 四段变长结构。
    std::string DeviceID;         // 服务端自陈「可被随意更改，不应依赖」（neomega add_player.go:60）
    int32_t BuildPlatform = 0;    // 设备平台；PlayerBuildPlatform(uuid) 据此返回
};

