#pragma once

// 房主房间状态机（NetherNet 信令 + 客人会话 + 插件宿主）。
// 具体实现（HostGuest/HostServerImpl）在 TanHostServer.cpp；入口只依赖这几个方法。
//
// 桥接模式与普通模式的差异全部封装在实现里：桥接开启时，客人登录由本地
// 最小会话处理、目标服务器登录由 BridgeTargetSession 终结。

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace tanhost {

struct HostConfig;

class HostServer {
public:
    static std::shared_ptr<HostServer> Create(const HostConfig& cfg);
    virtual ~HostServer() = default;

    virtual bool Start(std::string* err) = 0;
    virtual void Stop() = 0;

    // 启动器「主动转服」开关（桥接模式下无效）。
    virtual void SetAutoTransfer(bool on) = 0;
    // 桥接模式的进入节奏：N 秒延迟转发；0 = StartGame 后立即转发全部数据。
    // 运行期可改，对新进入的玩家立即生效。
    virtual void SetForwardDelaySeconds(int seconds) = 0;
    // 手动模式：true = 玩家进入世界后挂起后续数据，等 OpenForward 放行。
    virtual void SetManualForward(bool on) = 0;
    // 手动放行：nid 为空/"*" = 全体；返回放行的玩家数。
    virtual size_t OpenForward(const std::string& nid) = 0;
    // TanNewGuestResponse 里拿到的玩家数字 ID（配置页展示/插件用）。
    virtual void NoteGuestPlayer(const std::string& nid, uint32_t player_id) = 0;

    virtual bool TransferOneByNid(const std::string& nid,
                                  const std::string& host, int port) = 0;
    virtual void TransferAllNow(const std::string& host, int port) = 0;
    virtual bool KickOneByNid(const std::string& nid) = 0;

    // ---- 玩家连接控制（启动器控制文件 / 插件共用）----
    // nid 为空或 "*" 表示全体在线玩家。
    // 断开：先下发 Disconnect(5)，随后关闭通道；返回受影响（匹配到）的玩家数。
    virtual size_t DisconnectPlayers(const std::string& nid, int reason,
                                     const std::string& message) = 0;
    // 发送原始 MC 包（payload 不含包 ID）。返回成功入队的玩家数。
    virtual size_t SendPacketToPlayers(const std::string& nid, uint32_t packet_id,
                                       const std::vector<uint8_t>& payload) = 0;
    // 发送聊天消息（Text type=1）。返回成功入队的玩家数。
    virtual size_t SendTextToPlayers(const std::string& nid, const std::string& message) = 0;

    // ---- 玩家与目标服务器的连接控制（仅桥接模式）----
    // nid 为空或 "*" 表示全体在线玩家。
    // 断开：只拆客人到目标服务器的桥接会话，客人仍留在房间里（可在房间里重连目标）。
    // message 非空时先给客人发一条提示（聊天消息）；为空用内置提示。
    virtual size_t DisconnectTargets(const std::string& nid,
                                     const std::string& message) = 0;
    // 重连：为客人重新建立到目标服务器的会话；host/port 为空时用建房时的目标。
    virtual size_t ReconnectTargets(const std::string& nid, const std::string& host, int port) = 0;
    // 以该客人的身份向目标服务器发送一个原始 MC 包（需目标会话已就绪）。
    virtual size_t SendPacketToTargets(const std::string& nid, uint32_t packet_id,
                                       const std::vector<uint8_t>& payload) = 0;
};

} // namespace tanhost
