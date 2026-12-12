#include "TanLobby.h"
#include "Base64Cpp.h"
#include "CrashGuard.h"
#include "Logger.h"
#include "Network/TanCodec.h"
#include "Network/TanPeer.h"

#include <json/json.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <vector>

namespace {

// Tan 帧/包体编解码统一来自 Network/TanCodec.h（与 TanHost.cpp 共用）。
using tanproto::ChaCha8;
using tanproto::Cursor;
using tanproto::be16;
using tanproto::be32;
using tanproto::be64;
using tanproto::str_utf16;
using tanproto::str_u8;
using tanproto::encode_frame;
using tanproto::decode_frame;
using tanproto::kNonce;

//  基础工具

// 本地联机只有一次启动流程；把「最后走到哪一步」覆盖写到 tan_lobby.status，
// 进程即使被外部关闭/闪退，用户也能看到失败阶段（比翻控制台可靠）。
static void WriteTanStatus(const std::string& stage, const std::string& detail) {
    FILE* f = std::fopen("tan_lobby.status", "wb");
    if (!f) return;
    std::fprintf(f, "stage=%s\ndetail=%s\n", stage.c_str(), detail.c_str());
    std::fclose(f);
}

// 结构化进房结果（面向启动器；C++ 不输出面向用户的业务文案）。
static void WriteTanResult(const Json::Value& v) {
    Json::StreamWriterBuilder b;
    b["indentation"] = "";
    const std::string s = Json::writeString(b, v);
    FILE* f = std::fopen("tan_lobby.result", "wb");
    if (!f) return;
    std::fwrite(s.data(), 1, s.size(), f);
    std::fclose(f);
}

//  启动器（start.py）下发的进房参数
//  HTTP 查房、传输服选择、RakNet 密钥派生全部在启动器完成；
//  C++ 只负责 RakNet 连接/登录/进房/等 NotifyServerReady。
struct TransferServer {
    std::string ip;           // 列表里的 origin IP（信令 WS 用这个）
    std::string raknet_ip;    // ISP 加速地址（RakNet 用这个；为空时等于 ip）
    int raknet_port = 0;
    int signal_port = 0;
    int node_id = 0;          // 传输服列表里的节点 id（仅诊断用）
    std::string group;        // dockerA / dockerB（仅诊断用）
};

struct TanJoinInfo {
    uint32_t user_unique_id = 0;
    uint32_t room_owner_id = 0;
    uint32_t room_id = 0;
    uint32_t srv_id = 0;                // 房间指定的传输服节点 id（仅诊断用）
    uint32_t players = 0;               // 房间当前人数（仅诊断用，0 表示未知/无人）
    bool need_password = false;         // 房间是否需要密码（仅诊断用）
    bool self_owner = false;            // 机器人账号是否就是房主（仅诊断用）
    std::string server_type;            // dockerA / dockerB（仅诊断用）
    std::string player_name;
    std::string room_pass;
    std::string client_nethernet_id;
    std::string raknet_rand;   // 16 字节原始值（Base64 解码后）
    std::string aes_rand;      // 16
    std::string enc_key;       // 32
    std::string dec_key;       // 32
    std::vector<TransferServer> servers;

    // 策略由启动器下发（C++ 只按参数执行，不做业务决策）。
    int ready_wait_ms = 5000;        // 等 TanNotifyServerReady 的时长
    int overall_timeout_ms = 180000; // 整个进房流程总预算
};

static bool decode_b64_field(const Json::Value& root, const char* key, size_t want,
                             std::string* out, std::string* err) {
    if (!root.isMember(key) || !root[key].isString()) {
        if (err) *err = std::string("进房参数缺少字段: ") + key;
        return false;
    }
    std::string raw = Base64Cpp::base64_decode(root[key].asString());
    if (raw.size() != want) {
        if (err) *err = std::string(key) + " 长度错误（期望 "
            + std::to_string(want) + " 字节，实际 " + std::to_string(raw.size()) + "）";
        return false;
    }
    *out = std::move(raw);
    return true;
}

static bool read_u32_field(const Json::Value& root, const char* key,
                           uint32_t* out, std::string* err) {
    if (!root.isMember(key)) {
        if (err) *err = std::string("进房参数缺少字段: ") + key;
        return false;
    }
    const Json::Value& v = root[key];
    if (!(v.isUInt() || v.isUInt64() || v.isInt() || v.isInt64())) {
        if (err) *err = std::string(key) + " 不是整数";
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

static bool ParseTanJoinInfo(const std::string& json, TanJoinInfo* info, std::string* err) {
    Json::Value root;
    {
        Json::Reader reader;
        if (!reader.parse(json, root)) {
            if (err) *err = "本地联机参数不是合法 JSON";
            return false;
        }
    }

    if (!read_u32_field(root, "user_unique_id", &info->user_unique_id, err)) return false;
    if (!read_u32_field(root, "room_owner_id", &info->room_owner_id, err)) return false;
    if (!read_u32_field(root, "room_id", &info->room_id, err)) return false;
    if (info->user_unique_id == 0 || info->room_owner_id == 0 || info->room_id == 0) {
        if (err) *err = "进房参数中的 uid/房主/房间 ID 不能为 0";
        return false;
    }
    if (root["srv"].isUInt() || root["srv"].isInt()) {
        info->srv_id = static_cast<uint32_t>(root["srv"].asUInt64());
    }
    if (root["players"].isUInt() || root["players"].isInt()) {
        info->players = static_cast<uint32_t>(root["players"].asUInt64());
    }
    info->need_password = root["need_password"].isBool() && root["need_password"].asBool();
    info->self_owner = root["self_owner"].isBool() && root["self_owner"].asBool();
    info->server_type = root["server_type"].isString()
        ? root["server_type"].asString() : std::string();

    if (!root["player_name"].isString() || root["player_name"].asString().empty()) {
        if (err) *err = "进房参数缺少 player_name";
        return false;
    }
    info->player_name = root["player_name"].asString();
    if (info->player_name.size() > 255) {
        if (err) *err = "player_name 超过 255 字节（Tan 登录包用 uint8 长度）";
        return false;
    }
    info->room_pass = root["room_pass"].isString()
        ? root["room_pass"].asString() : std::string();
    info->client_nethernet_id = root["client_nethernet_id"].isString()
        ? root["client_nethernet_id"].asString() : std::string();
    if (info->client_nethernet_id.empty()) {
        if (err) *err = "进房参数缺少 client_nethernet_id";
        return false;
    }
    try {
        (void)std::stoull(info->client_nethernet_id);
    } catch (...) {
        if (err) *err = "client_nethernet_id 不是十进制整数";
        return false;
    }

    if (!decode_b64_field(root, "raknet_rand", 16, &info->raknet_rand, err)) return false;
    if (!decode_b64_field(root, "aes_rand", 16, &info->aes_rand, err)) return false;
    if (!decode_b64_field(root, "enc_key", 32, &info->enc_key, err)) return false;
    if (!decode_b64_field(root, "dec_key", 32, &info->dec_key, err)) return false;

    const Json::Value& servers = root["servers"];
    if (!servers.isArray() || servers.size() == 0) {
        if (err) *err = "进房参数缺少可用的传输服";
        return false;
    }
    for (Json::ArrayIndex i = 0; i < servers.size(); i++) {
        const Json::Value& s = servers[i];
        if (!s["ip"].isString() || s["ip"].asString().empty()) continue;
        const Json::Value& rp = s["raknet_port"];
        const Json::Value& sp = s["signal_port"];
        if (!(rp.isInt() || rp.isUInt()) || !(sp.isInt() || sp.isUInt())) continue;
        const Json::Int64 raknet_port = rp.asInt64();
        const Json::Int64 signal_port = sp.asInt64();
        if (raknet_port <= 0 || raknet_port > 65535 ||
            signal_port <= 0 || signal_port > 65535) {
            continue;
        }
        TransferServer ts;
        ts.ip = s["ip"].asString();
        ts.raknet_ip = ts.ip;
        if (s["raknet_ip"].isString() && !s["raknet_ip"].asString().empty()) {
            ts.raknet_ip = s["raknet_ip"].asString();
        }
        ts.raknet_port = static_cast<int>(raknet_port);
        ts.signal_port = static_cast<int>(signal_port);
        if (s["id"].isInt() || s["id"].isUInt()) {
            ts.node_id = static_cast<int>(s["id"].asInt64());
        }
        if (s["group"].isString()) {
            ts.group = s["group"].asString();
        }
        info->servers.push_back(std::move(ts));
    }
    if (info->servers.empty()) {
        if (err) *err = "进房参数中的传输服地址全部无效";
        return false;
    }

    // 进房策略（可选）：缺省值即当前默认行为，启动器可按需覆盖。
    const Json::Value& policy = root["policy"];
    if (policy.isObject()) {
        if (policy["ready_wait_ms"].isInt()) {
            const int v = policy["ready_wait_ms"].asInt();
            if (v > 0) info->ready_wait_ms = v;
        }
        if (policy["overall_timeout_ms"].isInt()) {
            const int v = policy["overall_timeout_ms"].asInt();
            if (v > 0) info->overall_timeout_ms = v;
        }
    }
    return true;
}

//  RakNet 裸连接（只收发 Tan 自定义帧，不走 MC 协议栈）
using Clock = std::chrono::steady_clock;

// Tan 响应包 ID（与服务端一致；见 nemc-tan-lobby-solver protocol/packet/id.go）
// 注意请求/响应是两套独立的 ID 空间，数值相同不代表同一种包。
enum : uint16_t {
    kTanLoginRequest      = 0,
    kTanLoginResponse     = 0,
    kTanEnterRoomRequest  = 3,
    kTanEnterRoomResponse = 3,
    kTanKickOutResponse   = 6,
    kTanNotifyServerReady = 7,
};

// 一次「连接 -> 登录 -> 进房 -> 等就绪」的完整尝试。
// 只执行一次，不做重试；失败原因通过 enter_code/kick/entered 回传给启动器。
struct JoinResult {
    bool ok = false;
    bool not_found = false;   // TanEnterRoom ErrorCode=1：本节点未登记该房间
    bool entered = false;     // 已进入房间（之后才可能等 Ready / 被踢）
    bool kick = false;        // TanKickOutResponse：房主拒绝
    int enter_code = -1;      // TanEnterRoomResponse.ErrorCode（-1 = 没收到响应）
    std::string error;        // 技术描述（面向日志/结果文件，不面向最终用户）
    std::string host_nethernet_id;
};

static Clock::time_point DeadlineAfter(Clock::time_point overall, int ms) {
    Clock::time_point t = Clock::now() + std::chrono::milliseconds(ms);
    return t < overall ? t : overall;
}

// 解析 TanNotifyServerReady 包体（4 个 StringUTF + 1 个 Bool）。
static bool ParseNotifyServerReady(const std::string& payload,
                                   std::string* nether_net_id, std::string* err) {
    Cursor c(payload);
    std::string server_addr, server_guid, rtc_room_id, nid;
    bool compress = false;
    if (!c.str_utf16(&server_addr) || !c.str_utf16(&server_guid) ||
        !c.str_utf16(&rtc_room_id) || !c.str_utf16(&nid) || !c.boolean(&compress)) {
        if (err) *err = "TanNotifyServerReady 解析失败";
        return false;
    }
    if (nid.empty()) {
        if (err) *err = "服务端未下发 NetherNetID";
        return false;
    }
    *nether_net_id = std::move(nid);
    return true;
}

// 单个传输服的完整进房尝试。密钥/随机数/房间信息都由启动器算好并通过
// TanJoinInfo 传入；这里只做 RakNet 侧动作，不再访问 HTTP。
static JoinResult AttemptJoin(const TransferServer& srv,
                              const TanJoinInfo& info,
                              Clock::time_point overall,
                              int ready_wait_ms) {
    JoinResult res;
    std::string err;

    tanhost::TanPeer peer;
    const std::string& raknet_ip = srv.raknet_ip.empty() ? srv.ip : srv.raknet_ip;
    if (!peer.Start(raknet_ip, srv.raknet_port, 8000, &err)) {
        res.error = err;
        return res;
    }
    if (!peer.WaitConnected(DeadlineAfter(overall, 8000), &err)) {
        res.error = err;
        return res;
    }
    LOG(LOG_NETWORK, "[TanLobby] raknet connected: ", raknet_ip, ":", srv.raknet_port,
        srv.raknet_ip == srv.ip ? "" : (" (origin " + srv.ip + ")").c_str());
    WriteTanStatus("raknet-connected", raknet_ip + ":" + std::to_string(srv.raknet_port));
    CrashGuard::SetPhase("tan-login");

    std::string login_payload;
    login_payload += be32(info.user_unique_id);
    login_payload += info.raknet_rand;
    login_payload += info.aes_rand;
    login_payload += str_u8(info.player_name);
    if (!peer.Send(encode_frame(kTanLoginRequest, login_payload, nullptr))) {
        res.error = "发送 TanLoginRequest 失败";
        return res;
    }

    const Clock::time_point login_deadline = DeadlineAfter(overall, 8000);
    std::string resp;
    uint16_t id = 0;
    bool got_login = false;
    while (Clock::now() < login_deadline) {
        std::string frame;
        if (!peer.Recv(&frame, login_deadline, &err)) {
            res.error = "Tan 登录无响应: " + err;
            return res;
        }
        if (!decode_frame(frame, nullptr, &id, &resp, &err)) {
            res.error = err;
            return res;
        }
        if (id == kTanLoginResponse) { got_login = true; break; }
    }
    if (!got_login) { res.error = "Tan 登录无响应"; return res; }

    Cursor lc(resp);
    int8_t login_code = 0;
    if (!lc.i8(&login_code)) { res.error = "TanLoginResponse 解析失败"; return res; }
    if (login_code != 0) {
        // 换节点可能换到另一台传输服，仍有机会成功，因此不标 fatal。
        res.error = "Tan 登录被拒绝，ErrorCode=" + std::to_string((int)login_code);
        return res;
    }
    LOG(LOG_NETWORK, "[TanLobby] tan login ok, enabling encryption");
    WriteTanStatus("tan-login-ok", "");
    CrashGuard::SetPhase("tan-enter-room");

    // 登录成功后所有出站/入站包都走 ChaCha8 无认证流加密。
    ChaCha8 enc(info.enc_key, kNonce);
    ChaCha8 dec(info.dec_key, kNonce);

    std::string enter_payload;
    enter_payload += be32(info.room_owner_id);
    enter_payload += be32(info.room_id);
    enter_payload += str_utf16(info.room_pass);
    enter_payload += be64(0);               // EnterTeamID
    enter_payload += be32(0);               // EnterToken
    enter_payload += be64(0);               // FollowTeamID
    enter_payload += str_utf16(info.client_nethernet_id);
    enter_payload += (char)1;               // SupportWebRTCCompress = true
    if (!peer.Send(encode_frame(kTanEnterRoomRequest, enter_payload, &enc))) {
        res.error = "发送 TanEnterRoomRequest 失败";
        return res;
    }

    const Clock::time_point enter_deadline = DeadlineAfter(overall, 10000);
    int8_t enter_code = -1;
    bool got_enter = false;
    // 房主可能抢在 EnterRoomResponse 之前下发 Ready（不同实现/网络抖动）。
    // 这里的包必须照常解密（推进 ChaCha8 计数器），并把 Ready 缓存下来，
    // 否则会先被丢掉、之后又永远等不到 —— 表现正是「卡在 entered room」。
    bool has_early_ready = false;
    std::string early_ready;
    while (Clock::now() < enter_deadline) {
        std::string frame;
        if (!peer.Recv(&frame, enter_deadline, &err)) {
            res.error = "进房无响应: " + err;
            return res;
        }
        if (!decode_frame(frame, &dec, &id, &resp, &err)) {
            res.error = err;
            return res;
        }
        if (id == kTanKickOutResponse) {
            res.kick = true;
            res.error = "TanKickOutResponse";
            return res;
        }
        if (id == kTanNotifyServerReady) {
            early_ready = resp;
            has_early_ready = true;
            continue;
        }
        if (id != kTanEnterRoomResponse) continue;
        Cursor c(resp);
        if (!c.i8(&enter_code)) { res.error = "TanEnterRoomResponse 解析失败"; return res; }
        got_enter = true;
        break;
    }
    if (!got_enter) { res.error = "等待 TanEnterRoomResponse 超时"; return res; }
    if (enter_code != 0) {
        // 业务语义由启动器决定：这里只回传错误码。
        res.enter_code = (int)enter_code;
        res.not_found = (enter_code == 1);
        res.error = "TanEnterRoom ErrorCode=" + std::to_string((int)enter_code);
        return res;
    }
    LOG(LOG_NETWORK, "[TanLobby] entered room via ", raknet_ip, ":", srv.raknet_port);
    WriteTanStatus("tan-enter-ok", "");
    CrashGuard::SetPhase("tan-notify-ready");
    res.entered = true;

    if (has_early_ready) {
        std::string nid;
        if (!ParseNotifyServerReady(early_ready, &nid, &err)) {
            res.error = err;
            return res;
        }
        LOG(LOG_INFO, "[TanLobby] ready (early) host_nid=", nid);
        res.host_nethernet_id = std::move(nid);
        res.ok = true;
        return res;
    }

    // 等服务端就绪：TanNotifyServerReady 的 NetherNetID 就是信令里的 To。
    // 房主不需要在游戏内点「同意」（客户端没有这个按键）：房主客户端收到
    // TanNewGuestResponse 后会自动下发 Ready，前提是房主在房间内、世界已加载。
    // 所以这里给房主客户端留出就绪时间：房间节点每次等 60 秒，其它节点 20 秒。
    const Clock::time_point ready_deadline = DeadlineAfter(overall, ready_wait_ms);
    WriteTanStatus("tan-wait-ready",
                   raknet_ip + ":" + std::to_string(srv.raknet_port)
                   + "（已进入房间，等待房主客户端就绪：房主需在房间内且世界已加载）");
    auto next_heartbeat = Clock::now() + std::chrono::seconds(10);
    while (Clock::now() < ready_deadline) {
        const Clock::time_point slice = (std::min)(next_heartbeat, ready_deadline);
        std::string frame;
        if (!peer.Recv(&frame, slice, &err)) {
            if (peer.Disconnected()) {
                res.error = "等待 TanNotifyServerReady 时连接断开: " + err;
                return res;
            }
            if (Clock::now() >= ready_deadline) break;
            LOG(LOG_WARN, "[TanLobby] still waiting host server ready ("
                          "房主在房间内且世界加载完成后会自动下发，无需点「同意」)");
            next_heartbeat = Clock::now() + std::chrono::seconds(10);
            continue;
        }
        if (!decode_frame(frame, &dec, &id, &resp, &err)) {
            res.error = err;
            return res;
        }
        if (id == kTanKickOutResponse) {
            res.kick = true;
            res.error = "TanKickOutResponse";
            return res;
        }
        if (id != kTanNotifyServerReady) {
            // 其它包（例如房间内其它客人的通知）会让 ChaCha8 计数器前进，
            // 必须照常解码但不能当成就绪包；把 id 打出来便于排障。
            LOG(LOG_NETWORK, "[TanLobby] waiting ready, ignored packet id=", id);
            continue;
        }

        std::string nid;
        if (!ParseNotifyServerReady(resp, &nid, &err)) {
            res.error = err;
            return res;
        }
        res.host_nethernet_id = std::move(nid);
        res.ok = true;
        return res;
    }
    res.error = "TanNotifyServerReady timeout after "
                + std::to_string(ready_wait_ms) + "ms";
    return res;
}

} // namespace

//  公开入口

void TanLobbyWriteStatus(const std::string& stage, const std::string& detail) {
    WriteTanStatus(stage, detail);
}

TanLobbyAccess TanLobbyJoin(const std::string& join_info_json, int timeout_ms) {
    TanLobbyAccess out;
    if (join_info_json.empty()) {
        out.error = "缺少本地联机参数（请使用启动器的「本地联机」按钮）";
        Json::Value r;
        r["ok"] = false;
        r["outcome"] = "bad_params";
        r["error"] = out.error;
        WriteTanResult(r);
        return out;
    }

    TanJoinInfo info;
    std::string err;
    if (!ParseTanJoinInfo(join_info_json, &info, &err)) {
        out.error = err;
        Json::Value r;
        r["ok"] = false;
        r["outcome"] = "bad_params";
        r["error"] = out.error;
        WriteTanResult(r);
        return out;
    }

    out.player_name = info.player_name;
    out.user_unique_id = info.user_unique_id;
    out.client_nethernet_id = info.client_nethernet_id;

    LOG(LOG_NETWORK, "[TanLobby] join info: room=", info.room_id,
        " owner=", info.room_owner_id, " uid=", info.user_unique_id,
        " srv=", info.srv_id, " type=", info.server_type,
        " players=", info.players, " need_password=", info.need_password,
        " self_owner=", info.self_owner, " servers=", info.servers.size());
    WriteTanStatus("join-start", "room=" + std::to_string(info.room_id));
    CrashGuard::SetPhase("tan-raknet-connect");

    // 策略由启动器下发；只尝试一个候选（不做重试）。
    const Clock::time_point overall = Clock::now()
        + std::chrono::milliseconds((std::max)(timeout_ms, info.overall_timeout_ms));
    int ready_wait_ms = info.ready_wait_ms;
    if (const char* env = std::getenv("TAN_READY_WAIT_MS")) {
        const int v = std::atoi(env);
        if (v > 0) ready_wait_ms = v;
    }

    const TransferServer& candidate = info.servers.front();
    const std::string& raknet_ip = candidate.raknet_ip.empty() ? candidate.ip : candidate.raknet_ip;
    LOG(LOG_NETWORK, "[TanLobby] join: ", raknet_ip, ":", candidate.raknet_port,
        " (signaling ", candidate.ip, ":", candidate.signal_port,
        ", node=", candidate.node_id, ", group=", candidate.group, ")");

    JoinResult r = AttemptJoin(candidate, info, overall, ready_wait_ms);

    std::string outcome;
    if (r.ok) {
        out.host_nethernet_id = r.host_nethernet_id;
        out.signaling_ip = candidate.ip;
        out.signaling_port = candidate.signal_port;
        out.ok = true;
        out.client_nethernet_id = info.client_nethernet_id;
        outcome = "ok";
        LOG(LOG_INFO, "[TanLobby] ready: host_nid=", out.host_nethernet_id,
            ", client_nid=", out.client_nethernet_id,
            ", signaling=", out.signaling_ip, ":", out.signaling_port);
        WriteTanStatus("ready", "host_nid=" + out.host_nethernet_id +
                                    " signaling=" + out.signaling_ip + ":" + std::to_string(out.signaling_port));
        CrashGuard::SetPhase("tan-ready");
    } else {
        if (r.kick) outcome = "kicked";
        else if (r.enter_code == 14) outcome = "wrong_password";
        else if (r.enter_code == 4) outcome = "room_full";
        else if (r.enter_code == 1) outcome = "not_found";
        else if (r.entered) outcome = "no_ready";
        else outcome = "network";
        out.error = r.error;
        LOG(LOG_WARN, "[TanLobby] join failed: ", r.error);
        WriteTanStatus("join-failed", r.error);
    }

    Json::Value result;
    result["ok"] = out.ok;
    result["outcome"] = outcome;
    result["room_id"] = (Json::UInt)info.room_id;
    result["room_owner_id"] = (Json::UInt)info.room_owner_id;
    result["user_unique_id"] = (Json::UInt)info.user_unique_id;
    result["srv"] = (Json::UInt)info.srv_id;
    result["self_owner"] = info.self_owner;
    result["need_password"] = info.need_password;
    result["enter_code"] = r.enter_code;
    result["host_nethernet_id"] = out.host_nethernet_id;
    result["client_nethernet_id"] = out.client_nethernet_id;
    result["signaling_ip"] = out.signaling_ip;
    result["signaling_port"] = out.signaling_port;
    result["player_name"] = out.player_name;
    result["error"] = out.error;
    WriteTanResult(result);
    return out;
}
