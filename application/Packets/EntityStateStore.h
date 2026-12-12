#pragma once

#include "PlayerList.h"
#include "StartGame.h"
#include <array>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

struct WorldStateSnapshot {
    bool available = false;
    int64_t playerEntityID = 0;
    int64_t entityRuntimeID = 0;
    int gamemode = 0;
    Vec3 position{};
};

// 玩家摘要：Python game_state.get_players() 只导出这些字段。
// 动画等大字符串），多玩家时一次查询就是数 MB 深拷贝，而导出字段全在摘要里。
struct PlayerSummary {
    std::array<uint8_t, 16> UUID{};
    int64_t EntityUniqueID = 0;
    std::string Username;
    std::string XUID;
    std::string PlatformChatID;
    int32_t BuildPlatform = 0;
    bool Teacher = false;
    bool Host = false;
    bool SubClient = false;
    int32_t PlayerColor = 0;
};

class EntityStateStore {
public:
    // 玩家摘要条数上限。Add 动作对「未见过的 UUID」一律算新玩家，异常或失步的
    // 服务端可以持续下发新 UUID 把这张表撑到无界（旧实现没有任何上限）——
    // 处置口径与 ActorDataStore::kMaxEntities 完全一致：满则丢弃新条目，
    // 不驱逐既有快照（驱逐会让刚进服的玩家时有时无，抖动比丢新条目更难查）。
    // 1024 远高于任何现有服务端的玩家列表规模（Bedrock 单服玩家数在百级）。
    static constexpr std::size_t kMaxPlayers = 1024;

    static void StorePlayers(const PlayerListPacket& packet);
    static void StoreWorld(const StartGame& packet);
    static std::vector<PlayerSummary> GetPlayerSummaries();
    static WorldStateSnapshot GetWorld();
    static void Clear();

private:
    static std::mutex s_mutex;
    // 只存摘要，不存 PlayerListEntry。
    //
    // 唯一读取方是 GetPlayerSummaries()，它导出的 11 个字段全在 PlayerSummary 里；
    // 而 PlayerListEntry 内嵌完整 PlayerSkin（皮肤像素 SkinData/CapeData、
    // GeometryData、AnimationData、PersonaPieces…），单个玩家可达数十 KB。
    // 旧实现把这些字节按玩家数常驻在全局静态表里直到断线 Clear，进服时一次性
    // 深拷贝、之后每次 Add 更新再整体覆盖一遍 —— 换来的是没有任何读取方的载荷。
    static std::vector<PlayerSummary> s_players;
    static WorldStateSnapshot s_world;
};
