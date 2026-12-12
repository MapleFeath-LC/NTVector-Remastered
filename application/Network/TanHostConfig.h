#pragma once

// 建房参数（启动器算好的 tan_host_info.json）与运行期目标文件。
// 纯数据 + 解析，不包含任何网络/线程状态。

#include <cstdint>
#include <map>
#include <string>
#include <utility>

namespace tanhost {

struct HostConfig {
    uint32_t user_unique_id = 0;
    std::string player_name;

    std::string raknet_ip;
    int raknet_port = 0;
    std::string signaling_ip;
    int signaling_port = 0;

    std::string raknet_rand;   // 16
    std::string aes_rand;      // 16
    std::string enc_key;       // 32
    std::string dec_key;       // 32

    std::string signing_seed_b64;    // URL-safe Base64（已转换）
    std::string signing_ticket_b64;  // URL-safe Base64

    std::string room_name;
    std::string room_password;
    uint8_t capacity = 10;
    uint8_t privacy = 0;
    uint32_t player_auth = 1;
    bool pvp = true;
    uint8_t owner_ping = 3;
    uint8_t perf_lv = 1;
    // RoomTips 字段。官方客户端（1.21.130.0）建房后的房间信息 tips 为：
    //   StringUTF(LevelID=游戏ID) + u8(GameType=1) + StringUTF("test") +
    //   i16(Vioce=0) + u8(ProtocolID=43) + StringUTF("1.21.130.0")
    // 注意：CreateRoom 请求里这个结构外层还有 u16 整段长度（容器），服务端解析
    // 后返回 /single-room-info 时才去掉该前缀；两者不能混用。
    uint8_t protocol_id = 43;
    uint8_t game_type = 1;
    std::string level_id = "World";
    std::string game_version = "1.21.130.0";

    std::string host_nid;      // NetherNetID（十进制字符串）

    std::string transfer_host;
    int transfer_port = 0;

    // 桥接模式（可选）：非空 = 把所有客人的数据包原样转发到该 Bedrock 服务器
    //（局域网 Geyser / BDS）。由 host info 的 bridge_host/bridge_port 或
    // 工作目录下的 tan_host_bridge.json 开启；为空时保持原来的「房间最小会话 + 转服」。
    std::string bridge_host;
    int bridge_port = 0;

    // 桥接模式的进入节奏：StartGame 立即转发（玩家先进入世界）。
    // forward_manual = false：之后的数据包延迟 forward_delay_seconds 秒自动转发；
    // forward_manual = true ：进入世界后先挂起，等启动器「开始转发」再放行。
    int forward_delay_seconds = 3;
    bool forward_manual = false;

    uint32_t room_id = 0;      // 建房成功后回填（结果文件用）
};

// 当前全局转服目标（启动器「转服」面板可随时修改）：tan_host_target.json
bool LoadGlobalTarget(std::string* host, int* port);

// 桥接目标（可选）：工作目录下的 tan_host_bridge.json
// forward_delay_seconds：进入世界后延迟转发秒数（缺省 3；0 = 不延迟）。
// forward_manual：true = 进入世界后挂起，等手动「开始转发」。
bool LoadBridgeTarget(std::string* host, int* port, int* forward_delay_seconds = nullptr,
                      bool* forward_manual = nullptr);

// 每玩家转服目标（启动器写 tan_host_players.json）
std::map<std::string, std::pair<std::string, int>> LoadPlayerTransfers();

// 解析建房参数 JSON（--TanHostInfo / --TanHostInfoFile）。
bool ParseHostInfo(const std::string& json, HostConfig* cfg, std::string* err);

} // namespace tanhost
