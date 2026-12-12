#include "Network/TanRoom.h"

#include "Core/CrashGuard.h"
#include "Core/Logger.h"
#include "Network/TanHostRuntime.h"

#include <cstdio>
#include <string>

namespace tanhost {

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

bool CreateTanRoom(const HostConfig& cfg, TanPeer* peer,
                   std::unique_ptr<ChaCha8>* enc_out, std::unique_ptr<ChaCha8>* dec_out,
                   uint32_t* room_id, int* create_code, std::string* err) {
    const Clock::time_point overall = Clock::now() + std::chrono::seconds(30);

    WriteHostStatus("raknet-connect", cfg.raknet_ip + ":" + std::to_string(cfg.raknet_port));
    if (!peer->Start(cfg.raknet_ip, cfg.raknet_port, 10000, err)) return false;
    const Clock::time_point connect_deadline =
        (std::min)(overall, Clock::now() + std::chrono::seconds(10));
    if (!peer->WaitConnected(connect_deadline, err)) return false;
    LOG(LOG_NETWORK, "[TanHost] raknet connected: ", cfg.raknet_ip, ":", cfg.raknet_port);

    std::string login;
    login += be32(cfg.user_unique_id);
    login += cfg.raknet_rand;
    login += cfg.aes_rand;
    login += str_u8(cfg.player_name);
    if (!peer->Send(encode_frame(kTanLoginRequest, login, nullptr))) {
        if (err) *err = "发送 TanLoginRequest 失败";
        return false;
    }

    const Clock::time_point login_deadline =
        (std::min)(overall, Clock::now() + std::chrono::seconds(10));
    uint16_t id = 0;
    std::string resp;
    bool got_login = false;
    while (Clock::now() < login_deadline) {
        std::string frame;
        if (!peer->Recv(&frame, login_deadline, err)) {
            if (err) *err = "Tan 登录无响应: " + *err;
            return false;
        }
        if (!decode_frame(frame, nullptr, &id, &resp, err)) return false;
        if (id == kTanLoginResponse) { got_login = true; break; }
    }
    if (!got_login) {
        if (err) *err = "Tan 登录无响应";
        return false;
    }
    Cursor lc(resp);
    int8_t code = 0;
    if (!lc.i8(&code)) {
        if (err) *err = "TanLoginResponse 解析失败";
        return false;
    }
    if (code != 0) {
        if (err) *err = "Tan 登录被拒绝，ErrorCode=" + std::to_string((int)code);
        return false;
    }
    WriteHostStatus("tan-login-ok", "");
    CrashGuard::SetPhase("tan-host-create-room");

    // 登录成功后启用 ChaCha8（方向不同、密钥顺序相反）。
    *enc_out = std::make_unique<ChaCha8>(cfg.enc_key, kNonce);
    *dec_out = std::make_unique<ChaCha8>(cfg.dec_key, kNonce);
    ChaCha8* enc = enc_out->get();
    ChaCha8* dec = dec_out->get();

    // TanCreateRoomRequest：字段顺序与 Go 参考实现一致。
    std::string create;
    create += (char)cfg.capacity;
    create += (char)cfg.privacy;
    create += str_utf16("");                        // Name（内置名称为空）
    {
        // CreateRoom 的 Tips 是容器：u16(整段长度) + 字段序列。
        // 服务端解析后，/single-room-info 返回的是去掉外层长度的字段序列。
        std::string tips;
        tips += str_utf16(cfg.level_id);            // LevelID（官方为 12 字符 base64 世界 ID）
        tips += (char)cfg.game_type;                // GameType
        tips += str_utf16("test");                  // ConstantTestString
        tips += be16(0);                            // Vioce
        tips += (char)cfg.protocol_id;              // ProtocolID（1.21.130.0=43 / 1.21.120.0=42）
        tips += str_utf16(cfg.game_version);        // GameVersion
        create += be16((uint16_t)tips.size());
        create += tips;
        LOG(LOG_INFO, "[TanHost] create room tips: level_id=", cfg.level_id,
            " game_type=", (int)cfg.game_type, " protocol_id=", (int)cfg.protocol_id,
            " game_version=", cfg.game_version, " tips_len=", tips.size());
    }
    create += (char)0;                              // ItemIDs 数量
    create += be32(0);                              // MinLevel
    create += (char)(cfg.pvp ? 1 : 0);              // PvP
    create += be64(0);                              // TeamID
    create += be32(cfg.player_auth);                // PlayerAuth
    create += str_utf16(cfg.room_password);         // Password
    create += str_utf16(cfg.room_name);             // Slogan（房间展示名）
    create += be64(0);                              // MapID
    create += (char)1;                              // EnableWebRTC
    create += (char)cfg.owner_ping;                 // OwnerPing
    create += (char)cfg.perf_lv;                    // PerfLv

    if (!peer->Send(encode_frame(kTanCreateRoomRequest, create, enc))) {
        if (err) *err = "发送 TanCreateRoomRequest 失败";
        return false;
    }

    WriteHostStatus("tan-create-room", "等待 CreateRoomResponse");
    const Clock::time_point create_deadline =
        (std::min)(overall, Clock::now() + std::chrono::seconds(10));
    *create_code = -1;
    bool got_create = false;
    while (Clock::now() < create_deadline) {
        std::string frame;
        if (!peer->Recv(&frame, create_deadline, err)) {
            if (err) *err = "建房无响应: " + *err;
            return false;
        }
        if (!decode_frame(frame, dec, &id, &resp, err)) return false;
        if (id != kTanCreateRoomResponse) {
            LOG(LOG_SCRIPTING, "[TanHost] waiting CreateRoomResponse, ignored packet id=", id);
            continue;
        }
        Cursor c(resp);
        int8_t rc = 0;
        if (!c.i8(&rc)) {
            if (err) *err = "TanCreateRoomResponse 解析失败";
            return false;
        }
        *create_code = (int)rc;
        if (rc != 0) {
            if (err) *err = "CreateRoom 失败，ErrorCode=" + std::to_string((int)rc);
            return false;
        }
        uint32_t rid = 0;
        if (!c.u32(&rid) || rid == 0) {
            if (err) *err = "TanCreateRoomResponse 缺少 RoomID";
            return false;
        }
        *room_id = rid;
        got_create = true;
        break;
    }
    if (!got_create) {
        if (err) *err = "等待 TanCreateRoomResponse 超时";
        return false;
    }
    return true;
}

} // namespace tanhost
