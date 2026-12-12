// 实体元数据缓存：runtime id -> 最近一次 SetActorData(39) 的快照。
//
#pragma once
#include "SetActorData.h"
#include <cstdint>
#include <mutex>
#include <unordered_map>
#include <vector>

class ActorDataStore
{
public:
    static constexpr size_t kMaxEntities = 512;

    // 合入一条下发：SetActorData 只带变化键，故按键**覆盖**而不是整包替换。
    static void Store(const SetActorData& pkt)
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        auto it = s_data.find(pkt.EntityRuntimeID);
        if (it == s_data.end()) {
            if (s_data.size() >= kMaxEntities) return;   // 满则丢弃新实体（不驱逐旧快照，避免抖动）
            it = s_data.emplace(pkt.EntityRuntimeID, SetActorData{}).first;
            it->second.EntityRuntimeID = pkt.EntityRuntimeID;
        }
        for (const auto& kv : pkt.Metadata) it->second.Metadata[kv.first] = kv.second;
        if (!pkt.Properties.integers.empty() || !pkt.Properties.floats.empty()) {
            it->second.Properties = pkt.Properties;
        }
        it->second.Tick = pkt.Tick;
        it->second.Parsed = true;
        it->second.Error.clear();
    }

    static void Remove(uint64_t runtime_id)
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        s_data.erase(runtime_id);
    }

    static void Clear()
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        s_data.clear();
    }

    // 取一份快照；返回 false 表示该 runtime id 没有元数据记录。
    // 出参按值拷贝：不能把容器内部引用交出去（锁一放就失效）。
    static bool TryGet(uint64_t runtime_id, SetActorData& out)
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        const auto it = s_data.find(runtime_id);
        if (it == s_data.end()) return false;
        out = it->second;
        return true;
    }

    // 旗标查询：key 传 EntityDataKeyFlags，bit 取 EntityDataFlag*。
    // 与 SetActorData::Flag 同口径 —— 键不存在 / 位为 0 都返回 false。

    // ★ 单键查询：只判存在，不拷整份元数据表。
    //
    // 为什么要：TryGet 是 out = it->second，而 SetActorData 含
    // std::map<uint32_t, ActorDataValue>，ActorDataValue 又带 std::string + Json::Value +
    // std::vector<uint8_t>。拷一份 = 每个键一次节点 malloc；
    // 玩家类实体常有 30~60 个键 ⇒ 30~60 次 malloc，全在 s_mutex 内。
    // 而 NeoHasActorData 只想知遒「有没有」。
    static bool Has(uint64_t runtime_id)
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        return s_data.find(runtime_id) != s_data.end();
    }

    // 单键取值：只拷那一项。用于 Number/String 查询。
    static bool GetValueCopy(uint64_t runtime_id, uint32_t key, ActorDataValue& out)
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        const auto it = s_data.find(runtime_id);
        if (it == s_data.end()) return false;
        const ActorDataValue* v = it->second.Find(key);
        if (!v) return false;
        out = *v;                    // 只拷 1 项（而不是整张表）
        return true;
    }
    static bool GetFlag(uint64_t runtime_id, uint32_t key, uint32_t bit)
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        const auto it = s_data.find(runtime_id);
        if (it == s_data.end()) return false;
        return it->second.Flag(key, bit);
    }

    static std::vector<uint64_t> RuntimeIds()
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        std::vector<uint64_t> ids;
        ids.reserve(s_data.size());
        for (const auto& kv : s_data) ids.push_back(kv.first);
        return ids;
    }

private:
    // inline 静态成员（C++17）：头文件里直接给出定义，无需 .cpp。
    inline static std::mutex s_mutex;
    inline static std::unordered_map<uint64_t, SetActorData> s_data;
};
