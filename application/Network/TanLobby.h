#pragma once
#include <cstdint>
#include <string>

// 网易版「本地联机」（Tan Lobby）进房结果。
// 只负责 Tan 侧：HTTP 查房/选传输服 + RakNet 登录/进房 + 拿服务端 NetherNetID。
// 后续的 NetherNet 信令/WebRTC 由现有 TanLobbyGameCtx 复用，不在这里重复实现。
struct TanLobbyAccess {
    bool        ok = false;
    std::string error;

    std::string host_nethernet_id;     // 服务端下发（TanNotifyServerReady），信令里的 To
    std::string client_nethernet_id;   // 本次进房登记的客户端 ID，信令 URL 第一段
    std::string signaling_ip;
    int         signaling_port = 0;
    uint32_t    user_unique_id = 0;
    std::string player_name;
};

// join_info_json：启动器（start.py）算好并以 JSON 下发的进房参数，包含
// 房间/传输服候选、RakNet 随机数与 ChaCha8 密钥、客户端 NetherNetID。
// HTTP 查房、选服与密钥派生都在启动器完成，这里只做 RakNet 连接/登录/进房。
// timeout_ms：RakNet 建连/单步等待上限（整体截止时间至少 60s）。
TanLobbyAccess TanLobbyJoin(const std::string& join_info_json, int timeout_ms);

// 把「当前走到哪一步」覆盖写到工作目录的 tan_lobby.status。
// 进房之后的 NetherNet 信令 / WebRTC 阶段同样复用这个文件：进程异常退出时，
// 启动器可以据此判断失败发生在 RakNet 进房还是信令/WebRTC。
void TanLobbyWriteStatus(const std::string& stage, const std::string& detail);
