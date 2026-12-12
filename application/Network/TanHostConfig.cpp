#include "Network/TanHostConfig.h"

#include "Network/TanHostUtil.h"
#include "Crypto/Base64Cpp.h"

#include <algorithm>

namespace tanhost {

namespace {

bool ReadU32(const Json::Value& root, const char* key, uint32_t* out, std::string* err) {
    const Json::Value& v = root[key];
    if (!(v.isUInt() || v.isUInt64() || v.isInt() || v.isInt64())) {
        if (err) *err = std::string("建房参数缺少整数字段: ") + key;
        return false;
    }
    const Json::UInt64 u = v.asUInt64();
    if (u > 0xFFFFFFFFull) {
        if (err) *err = std::string(key) + " 超出 uint32 范围";
        return false;
    }
    *out = static_cast<uint32_t>(u);
    return true;
}

bool ReadInt(const Json::Value& root, const char* key, int* out, int minv, int maxv,
             std::string* err) {
    const Json::Value& v = root[key];
    if (!(v.isInt() || v.isUInt())) {
        if (err) *err = std::string("建房参数缺少整数字段: ") + key;
        return false;
    }
    const Json::Int64 n = v.asInt64();
    if (n < minv || n > maxv) {
        if (err) *err = std::string(key) + " 超出范围 [" + std::to_string(minv) + ","
                       + std::to_string(maxv) + "]";
        return false;
    }
    *out = static_cast<int>(n);
    return true;
}

bool DecodeB64Exact(const Json::Value& root, const char* key, size_t want,
                    std::string* out, std::string* err) {
    if (!root[key].isString()) {
        if (err) *err = std::string("建房参数缺少字段: ") + key;
        return false;
    }
    *out = Base64Cpp::base64_decode(root[key].asString());
    if (out->size() != want) {
        if (err) *err = std::string(key) + " 长度=" + std::to_string(out->size())
                       + "，期望 " + std::to_string(want);
        return false;
    }
    return true;
}

// 同名包装：实现已收敛到 TanHostUtil.h 的 tanhost::ToUrlSafe。
// 保留本文件内部名字不改调用点，但不再有第二份实现。
std::string to_url_safe(std::string b64) { return ToUrlSafe(std::move(b64)); }

} // namespace

bool LoadGlobalTarget(std::string* host, int* port) {
    const std::string text = ReadTextFile("tan_host_target.json");
    if (text.empty()) return false;
    Json::Value root;
    if (!ParseJson(text, root) || !root.isObject()) return false;
    const std::string h = root["host"].asString();
    const int p = root["port"].asInt();
    if (h.empty() || p <= 0 || p > 65535) return false;
    *host = h;
    *port = p;
    return true;
}

bool LoadBridgeTarget(std::string* host, int* port, int* forward_delay_seconds,
                      bool* forward_manual) {
    const std::string text = ReadTextFile("tan_host_bridge.json");
    if (text.empty()) return false;
    Json::Value root;
    if (!ParseJson(text, root) || !root.isObject()) return false;
    const std::string h = root["host"].asString();
    const int p = root["port"].asInt();
    if (h.empty() || p <= 0 || p > 65535) return false;
    *host = h;
    *port = p;
    if (forward_delay_seconds) {
        // 兼容旧键名 fake_world_seconds（含义已改为「进入世界后延迟转发」）。
        const Json::Value& v = (root["forward_delay_seconds"].isInt()
                                || root["forward_delay_seconds"].isUInt())
            ? root["forward_delay_seconds"] : root["fake_world_seconds"];
        if (v.isInt() || v.isUInt()) {
            *forward_delay_seconds = (int)(std::max)(0, (std::min)((int)v.asInt64(), 30));
        }
    }
    if (forward_manual) {
        const std::string mode = root["forward_mode"].asString();
        if (mode == "manual") *forward_manual = true;
        else if (mode == "auto" || mode == "immediate") *forward_manual = false;
        else if (root["forward_manual"].isBool()) *forward_manual = root["forward_manual"].asBool();
    }
    return true;
}

std::map<std::string, std::pair<std::string, int>> LoadPlayerTransfers() {
    std::map<std::string, std::pair<std::string, int>> out;
    const std::string text = ReadTextFile("tan_host_players.json");
    if (text.empty()) return out;
    Json::Value root;
    if (!ParseJson(text, root) || !root["players"].isObject()) return out;
    for (const auto& nid : root["players"].getMemberNames()) {
        const Json::Value& v = root["players"][nid];
        const std::string host = v["host"].asString();
        const int port = v["port"].asInt();
        if (!host.empty() && port > 0 && port <= 65535) {
            out[nid] = std::make_pair(host, port);
        }
    }
    return out;
}

bool ParseHostInfo(const std::string& json, HostConfig* cfg, std::string* err) {
    Json::Value root;
    if (!ParseJson(json, root) || !root.isObject()) {
        if (err) *err = "建房参数不是合法 JSON";
        return false;
    }
    if (!ReadU32(root, "user_unique_id", &cfg->user_unique_id, err)) return false;
    if (cfg->user_unique_id == 0) {
        if (err) *err = "user_unique_id 不能为 0";
        return false;
    }
    if (!root["player_name"].isString() || root["player_name"].asString().empty()) {
        if (err) *err = "建房参数缺少 player_name";
        return false;
    }
    cfg->player_name = root["player_name"].asString();
    if (cfg->player_name.size() > 255) {
        if (err) *err = "player_name 超过 255 字节（Tan 登录包用 uint8 长度）";
        return false;
    }

    if (!root["raknet_ip"].isString() || root["raknet_ip"].asString().empty()) {
        if (err) *err = "建房参数缺少 raknet_ip";
        return false;
    }
    cfg->raknet_ip = root["raknet_ip"].asString();
    if (!ReadInt(root, "raknet_port", &cfg->raknet_port, 1, 65535, err)) return false;

    if (!root["signaling_ip"].isString() || root["signaling_ip"].asString().empty()) {
        if (err) *err = "建房参数缺少 signaling_ip";
        return false;
    }
    cfg->signaling_ip = root["signaling_ip"].asString();
    if (!ReadInt(root, "signaling_port", &cfg->signaling_port, 1, 65535, err)) return false;

    if (!DecodeB64Exact(root, "raknet_rand", 16, &cfg->raknet_rand, err)) return false;
    if (!DecodeB64Exact(root, "aes_rand", 16, &cfg->aes_rand, err)) return false;
    if (!DecodeB64Exact(root, "enc_key", 32, &cfg->enc_key, err)) return false;
    if (!DecodeB64Exact(root, "dec_key", 32, &cfg->dec_key, err)) return false;

    std::string seed_raw, ticket_raw;
    if (!DecodeB64Exact(root, "signaling_seed_b64", 16, &seed_raw, err)) return false;
    if (!root["signaling_ticket_b64"].isString()) {
        if (err) *err = "建房参数缺少 signaling_ticket_b64";
        return false;
    }
    ticket_raw = Base64Cpp::base64_decode(root["signaling_ticket_b64"].asString());
    if (ticket_raw.size() != 16 && ticket_raw.size() != 32) {
        if (err) *err = "signaling_ticket_b64 长度=" + std::to_string(ticket_raw.size())
                       + "，期望 16 或 32";
        return false;
    }
    cfg->signing_seed_b64 = to_url_safe(Base64Cpp::base64_encode(seed_raw));
    cfg->signing_ticket_b64 = to_url_safe(Base64Cpp::base64_encode(ticket_raw));

    cfg->room_name = root["room_name"].isString() ? root["room_name"].asString() : std::string();
    cfg->room_password = root["room_password"].isString()
        ? root["room_password"].asString() : std::string();
    if (cfg->room_name.size() > 0xFFFF || cfg->room_password.size() > 0xFFFF) {
        if (err) *err = "房间名/密码超过 65535 字节";
        return false;
    }
    int capacity = 10;
    if (root["capacity"].isInt() || root["capacity"].isUInt()) {
        capacity = (int)root["capacity"].asInt64();
    }
    if (capacity < 2 || capacity > 255) {
        if (err) *err = "capacity 需在 2..255（房主自己也占一个位置）";
        return false;
    }
    cfg->capacity = (uint8_t)capacity;

    if (root["privacy"].isInt() || root["privacy"].isUInt()) {
        cfg->privacy = (uint8_t)(std::max)(0, (std::min)((int)root["privacy"].asInt64(), 1));
    }
    if (root["player_auth"].isInt() || root["player_auth"].isUInt()) {
        cfg->player_auth = (uint32_t)(std::max)(0, (std::min)((int)root["player_auth"].asInt64(), 3));
    }
    if (root["pvp"].isBool()) cfg->pvp = root["pvp"].asBool();
    if (root["owner_ping"].isInt() || root["owner_ping"].isUInt()) {
        cfg->owner_ping = (uint8_t)(std::max)(0, (std::min)((int)root["owner_ping"].asInt64(), 255));
    }
    if (root["perf_lv"].isInt() || root["perf_lv"].isUInt()) {
        cfg->perf_lv = (uint8_t)(std::max)(0, (std::min)((int)root["perf_lv"].asInt64(), 255));
    }
    if (root["protocol_id"].isInt() || root["protocol_id"].isUInt()) {
        cfg->protocol_id = (uint8_t)(std::max)(0, (std::min)((int)root["protocol_id"].asInt64(), 255));
    }
    if (root["game_type"].isInt() || root["game_type"].isUInt()) {
        cfg->game_type = (uint8_t)(std::max)(0, (std::min)((int)root["game_type"].asInt64(), 255));
    }
    if (root["level_id"].isString() && !root["level_id"].asString().empty()) {
        cfg->level_id = root["level_id"].asString();
    }
    if (cfg->level_id.size() > 0xFFFF) {
        if (err) *err = "level_id 过长";
        return false;
    }
    if (root["game_version"].isString() && !root["game_version"].asString().empty()) {
        cfg->game_version = root["game_version"].asString();
    }
    if (cfg->game_version.size() > 0xFFFF) {
        if (err) *err = "game_version 过长";
        return false;
    }

    // 转服目标可选：启动器已改为在「转服」面板里随时配置（tan_host_target.json）。
    // 这里保留解析是为了兼容旧版启动器传入的 tan_host_info.json。
    if (root["transfer_host"].isString()) {
        cfg->transfer_host = root["transfer_host"].asString();
    }
    if (root["transfer_port"].isInt() || root["transfer_port"].isUInt()) {
        cfg->transfer_port = (int)root["transfer_port"].asInt64();
    }

    // 桥接目标可选：新启动器可直接写进 host info；旧启动器用 tan_host_bridge.json。
    if (root["bridge_host"].isString()) {
        cfg->bridge_host = root["bridge_host"].asString();
    }
    if (root["bridge_port"].isInt() || root["bridge_port"].isUInt()) {
        cfg->bridge_port = (int)root["bridge_port"].asInt64();
    }
    if (root["forward_delay_seconds"].isInt() || root["forward_delay_seconds"].isUInt()) {
        cfg->forward_delay_seconds = (int)(std::max)(0, (std::min)(
            (int)root["forward_delay_seconds"].asInt64(), 30));
    }
    else if (root["fake_world_seconds"].isInt() || root["fake_world_seconds"].isUInt()) {
        // 兼容旧启动器：字段含义已改为「进入世界后延迟转发」。
        cfg->forward_delay_seconds = (int)(std::max)(0, (std::min)(
            (int)root["fake_world_seconds"].asInt64(), 30));
    }
    // 进入节奏：auto（延迟 N 秒自动转发）/ manual（启动器点「开始转发」）。
    if (root["forward_mode"].isString()) {
        const std::string mode = root["forward_mode"].asString();
        if (mode == "manual") cfg->forward_manual = true;
        else if (mode == "auto" || mode == "immediate") cfg->forward_manual = false;
    }
    else if (root["forward_manual"].isBool()) {
        cfg->forward_manual = root["forward_manual"].asBool();
    }

    if (root["host_nethernet_id"].isString()) {
        cfg->host_nid = root["host_nethernet_id"].asString();
    }
    else if (root["host_nethernet_id"].isUInt64() || root["host_nethernet_id"].isUInt()) {
        cfg->host_nid = std::to_string(root["host_nethernet_id"].asUInt64());
    }
    if (cfg->host_nid.empty()) {
        // 与原生客户端 GetRandomData 一致：int64 正区间。
        const uint64_t nid = 1 + (RandomU64() % 9223372036854775806ull);
        cfg->host_nid = std::to_string(nid);
    }
    else {
        bool digits = !cfg->host_nid.empty();
        for (char c : cfg->host_nid) {
            if (c < '0' || c > '9') { digits = false; break; }
        }
        if (!digits) {
            if (err) *err = "host_nethernet_id 不是十进制整数";
            return false;
        }
    }
    return true;
}

} // namespace tanhost
