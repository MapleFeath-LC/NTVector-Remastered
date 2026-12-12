#pragma once

// Tan 传输服（RakNet）侧的建房逻辑：
//   · TanPeer —— 裸 RakNet 连接，定义在 Network/TanPeer.h（与 TanLobby 共用）；
//   · CreateTanRoom —— TanLogin + TanCreateRoom，成功后启用 ChaCha8。
//
// 与房主房间/桥接无关，单独成一个模块便于复用与阅读。

#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>

#include "Network/TanCodec.h"
#include "Network/TanHostConfig.h"
#include "Network/TanHostUtil.h"
#include "Network/TanPeer.h"


namespace tanhost {

// Tan 包 ID（请求/响应是两套独立 ID 空间）
enum : uint16_t {
    kTanLoginRequest       = 0,
    kTanLoginResponse      = 0,
    kTanCreateRoomRequest  = 1,
    kTanCreateRoomResponse = 1,
    kTanNewGuestResponse   = 4,
    kTanLeaveRoomResponse  = 5,
    kTanKickOutResponse    = 6,
    kTanNotifyServerReady  = 7,
};

bool CreateTanRoom(const HostConfig& cfg, TanPeer* peer,
                   std::unique_ptr<tanproto::ChaCha8>* enc_out,
                   std::unique_ptr<tanproto::ChaCha8>* dec_out,
                   uint32_t* room_id, int* create_code, std::string* err);

} // namespace tanhost
