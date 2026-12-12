#pragma once

#include "PacketBase.h"
#include <array>
#include <cstdint>
#include <string>
#include <vector>

// PlayerList 动作类型（协议 PlayerRecords.type: u8 mapper）
enum class PlayerListPacketType : uint8_t {
    Add = 0,
    Remove = 1,
};

// 兼容常量：我方与其它簇的调用点仍按这两个名字比较 ActionType
constexpr uint8_t PlayerListActionAdd = static_cast<uint8_t>(PlayerListPacketType::Add);
constexpr uint8_t PlayerListActionRemove = static_cast<uint8_t>(PlayerListPacketType::Remove);

// ===== 标准布局（minecraft-data 1.21.120 Skin / PlayerRecords） =====

struct PlayerSkinImage {
    int32_t Width = 0;
    int32_t Height = 0;
    std::vector<uint8_t> Data;
};

struct PlayerSkinAnimation {
    PlayerSkinImage SkinImage;
    int32_t AnimationType = 0;
    float AnimationFrames = 0.0f;
    float ExpressionType = 0.0f;
};

struct PlayerPersonaPiece {
    std::string PieceID;
    std::string PieceType;
    std::string PackID;
    bool IsDefaultPiece = false;
    std::string ProductID;
};

struct PlayerPieceTintColors {
    std::string PieceType;
    std::vector<std::string> Colors;
};

struct PlayerSkin {
    std::string SkinID;
    std::string PlayFabID;
    std::string SkinResourcePatch;

    PlayerSkinImage SkinImage;
    std::vector<PlayerSkinAnimation> Animations;
    PlayerSkinImage CapeImage;
    std::string GeometryData;
    std::string GeometryDataVersion;
    std::string AnimationData;
    std::string CapeID;
    std::string FullID;
    std::string ArmSize;
    std::string SkinColour;
    std::vector<PlayerPersonaPiece> PersonaPieceRecords;
    std::vector<PlayerPieceTintColors> PieceTintColorRecords;
    bool PremiumSkin = false;
    bool PersonaSkin = false;
    bool PersonaCapeOnClassicSkin = false;
    bool PrimaryUser = false;
    bool OverrideAppearance = false;

    // Trusted 只作为对外字段保留（Python 事件里会读），协议表 1.21.120 的 Skin
    // 到 overriding_player_appearance 就结束，线上没有这个字节，读侧不再读它。
    bool Trusted = false;

    // ===== 兼容视图：Python/engine_wrapper.h 的事件转换层按旧名字取字段 =====
    int32_t SkinImageWidth = 0;
    int32_t SkinImageHeight = 0;
    std::vector<uint8_t> SkinData;
    uint32_t AnimationCount = 0;
    int32_t CapeImageWidth = 0;
    int32_t CapeImageHeight = 0;
    std::string CapeData;
    std::vector<uint8_t> SkinGeometry;
    std::vector<uint8_t> GeometryDataEngineVersion;
    std::vector<std::string> PersonaPieces;
    std::vector<std::string> PieceTintColours;
};

struct PlayerListEntry {
    std::array<uint8_t, 16> UUID{};
    int64_t EntityUniqueID = 0;        // zigzag64
    std::string Username;
    std::string XUID;
    std::string PlatformChatID;
    int32_t BuildPlatform = 0;
    PlayerSkin Skin;
    bool Teacher = false;
    bool Host = false;
    bool SubClient = false;
    int32_t PlayerColor = 0;

    // 兼容名：解码时与 PlayerColor 同值（调用点 Python/engine_wrapper.h 仍在用）
    int32_t Unknown = 0;
};

class PlayerListPacket : public PacketBase
{
public:
    uint32_t ID() const override;
    void Deserializ(const std::vector<unsigned char>& pack) override;
    std::vector<unsigned char> Serializ() override;

    PlayerListPacketType Action = PlayerListPacketType::Add;
    uint8_t ActionType = PlayerListActionAdd;   // 与 Action 保持同步（对外沿用旧名字）
    std::vector<PlayerListEntry> Entries;
    std::vector<bool> Verified;                 // 仅 Add 分支存在

    std::vector<std::string> GetPlayerNames() const;
    bool IsAddAction() const { return Action == PlayerListPacketType::Add; }
    bool IsRemoveAction() const { return Action == PlayerListPacketType::Remove; }
};

// 我方调用点（CallbackManager/engine_wrapper）用的是旧名 PlayerList，保留为别名
using PlayerList = PlayerListPacket;
