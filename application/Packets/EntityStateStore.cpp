#include "EntityStateStore.h"
#include <algorithm>
#include <unordered_map>
#include <unordered_set>

namespace {

// UUID 是 std::array<uint8_t,16>（不是字符串）。这里提供一个轻量散列，
// 采用「乘 131 累加」的多项式散列：在 32/64 位平台上结果均确定，
// 不依赖 <bit>/平台字长，便于 Windows / Linux / Termux 三端行为一致。
struct UuidHash {
    size_t operator()(const std::array<uint8_t, 16>& uuid) const noexcept {
        size_t h = 0;
        for (uint8_t b : uuid) h = h * 131u + b;
        return h;
    }
};

// 入站条目 -> 对外摘要。只取 GetPlayerSummaries 真正导出的字段，
// 皮肤等载荷留在 PlayerListPacket 里（它随回调结束就释放），不进这张常驻表。
PlayerSummary MakeSummary(const PlayerListEntry& e) {
    PlayerSummary s;
    s.UUID = e.UUID;
    s.EntityUniqueID = e.EntityUniqueID;
    s.Username = e.Username;
    s.XUID = e.XUID;
    s.PlatformChatID = e.PlatformChatID;
    s.BuildPlatform = e.BuildPlatform;
    s.Teacher = e.Teacher;
    s.Host = e.Host;
    s.SubClient = e.SubClient;
    s.PlayerColor = e.PlayerColor;
    return s;
}

}  // namespace

std::mutex EntityStateStore::s_mutex;
std::vector<PlayerSummary> EntityStateStore::s_players;
WorldStateSnapshot EntityStateStore::s_world;

void EntityStateStore::StorePlayers(const PlayerListPacket& packet)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    if (packet.IsAddAction()) {
        // 改为先建一次 UUID→下标 索引（O(players)），再单趟插入/更新（O(entries)）。
        // 结果与逐条 find_if 完全等价（首个同 UUID 条目被就地更新，其余按序追加）。
        std::unordered_map<std::array<uint8_t, 16>, size_t, UuidHash> index;
        index.reserve(s_players.size() * 2 + 1);
        for (size_t i = 0; i < s_players.size(); ++i) index.emplace(s_players[i].UUID, i);
        for (const auto& incoming : packet.Entries) {
            auto it = index.find(incoming.UUID);
            if (it == index.end()) {
                if (s_players.size() >= kMaxPlayers) continue;   // 满则丢弃新玩家（见头文件）
                index.emplace(incoming.UUID, s_players.size());
                s_players.push_back(MakeSummary(incoming));
            } else {
                s_players[it->second] = MakeSummary(incoming);
            }
        }
    } else {
        // ⇒ O(entries × players)。改为先收集待移除 UUID 集合（一次 O(entries)），
        // 再单趟剔除（一次 O(players)），结果集合与逐条 erase 完全等价。
        std::unordered_set<std::array<uint8_t, 16>, UuidHash> removed;
        removed.reserve(packet.Entries.size() * 2 + 1);
        for (const auto& e : packet.Entries) removed.insert(e.UUID);
        s_players.erase(
            std::remove_if(s_players.begin(), s_players.end(),
                           [&](const auto& current) {
                               return removed.count(current.UUID) != 0;
                           }),
            s_players.end());
    }
}

void EntityStateStore::StoreWorld(const StartGame& packet)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    s_world.available = true;
    s_world.playerEntityID = packet.playerEntityID;
    s_world.entityRuntimeID = packet.EntityRuntimeID;
    s_world.gamemode = packet.gamemode;
    s_world.position = packet.PlayerPosition;
}

std::vector<PlayerSummary> EntityStateStore::GetPlayerSummaries()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    // 表里已经是摘要本身，直接整表拷贝即可（三个短字符串基本都走 SSO）。
    return s_players;
}

WorldStateSnapshot EntityStateStore::GetWorld()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    return s_world;
}

void EntityStateStore::Clear()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    s_players.clear();
    s_world = {};
}
