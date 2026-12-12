#pragma once

// 登录链解析、握手密钥、StartGame/资源包构造（协议字段的唯一实现）。
// 从 TanHostServer.cpp 拆出；会话/登录流程只调用这里的函数。

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace tanhost {

struct HostConfig;
struct HostGuest;

// 房间（NetherNet）模式默认不走加密握手：实测网易客户端在此模式下只等 PlayStatus，
// 收到 id=3 不会回 ClientToServerHandshake，随后一直等待直至连接超时。
inline constexpr bool kUseEncryptionHandshake = false;

bool ParseLoginChain(const std::vector<uint8_t>& msg, size_t begin, size_t end,
                     std::string* chain_json, std::string* skin_jwt = nullptr);
std::string ExtractClientPublicKey(const std::string& chain_json);
std::string ExtractClientDisplayName(const std::string& chain_json);
std::string ExtractSkinDataJson(const std::string& skin_jwt);
bool PrepareHandshakeKeys(HostGuest* st, const std::string& client_pub_b64, std::string* err);
bool VerifyHandshakeJwt(const std::string& jwt, const std::string& x5u_b64);
std::string BuildHandshakeJwt(const HostGuest& st);
std::string EngineVersion(const std::string& game_version);
std::vector<uint8_t> BuildStartGamePacket(const HostConfig& cfg);
std::vector<uint8_t> BuildResourcePacksInfoPacket();
std::vector<uint8_t> BuildResourcePackStackPacket();

} // namespace tanhost