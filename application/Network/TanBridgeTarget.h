#pragma once

// 桥接的目标服务器会话（「客户端侧」）：
//   · 网易客户端在本地联机房间模式下不回应 ServerToClientHandshake，
//     而 Geyser/BDS 强制要求加密会话，因此桥必须在本地终结登录与加密；
//   · 每个客人一条独立 RakNet 会话，用 LoginAuth::LoginLocal 自签登录链；
//   · 登录完成（收到 StartGame）后，只把玩法包交给 HostServer 写回客人。
//
// 具体实现放在 TanBridgeTarget.cpp（内含 PIMPL），这里只暴露稳定接口，
// 避免把加密/压缩/登录状态机塞进 TanHost.cpp。

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace tanhost {

// 桥接目标连通性自检：临时建一条 RakNet 连接，只走 RakNet 握手、不发任何 MC 包。
// 仅用于日志诊断；失败不阻止建房（客人进房时还会重连目标）。
bool TestBridgeTarget(const std::string& host, int port, int timeout_ms, std::string* detail);

// 桥接诊断日志（tan_host.bridge.log）；记录下行包 ID 序列。
void AppendBridgeLog(const std::string& line);

class BridgeTargetSession {
public:
    // 目标服务器 -> 客人：message 是「varint 长度 + 包体」的完整 MC 消息，
    // 由 HostServer 用客人侧的压缩流（不加密）写回。
    // 以右值传递，接收方可直接 move 进发送队列，避免每批一次整包拷贝。
    using PacketSink = std::function<bool(std::vector<uint8_t>&& message)>;

    BridgeTargetSession(std::string host, int port, std::string player_name,
                        std::string skin_data, std::string label, uint32_t protocol_version,
                        PacketSink sink);
    ~BridgeTargetSession();

    BridgeTargetSession(const BridgeTargetSession&) = delete;
    BridgeTargetSession& operator=(const BridgeTargetSession&) = delete;

    void Start();
    void Stop();
    // 只置退出标志、不 join：供 libdatachannel 回调线程使用（避免与 dc->send 死锁）。
    // 真正回收由 TickLoop 持有对象后调用 Stop()/析构。
    void RequestStop();

    // 预连接路径：客人 Login 解析出显示名/皮肤后补上登录信息。
    // 目标线程会在下一轮循环里生成登录链并发送 Login（不在客人回调线程里做）。
    // 已发送 Login 后调用无效果（客人身份只初始化一次）。
    void SetLoginInfo(std::string player_name, std::string skin_data);

    // 进入世界后的转发延迟：目标 StartGame 立即下发（玩家先进入世界），
    // 之后的目标 -> 客人数据先攒着，delay_ms 后按序放行（0 = 不延迟）。
    // 必须在 Start/Restart 之前设置。
    void SetPostStartDelay(int64_t delay_ms);

    // 手动模式：true = StartGame 后挂起后续数据，直到 OpenForwardGate 放行。
    void SetPostStartHold(bool hold);
    // 立即放行挂起的数据（手动模式 / 提前开闸）。
    void OpenForwardGate();
    // 玩家真正进入世界（SetLocalPlayerAsInitialised）：等待从这里才开始计时。
    void NotifyPlayerEnteredWorld();

    // 重连：用新目标地址重建会话（对象指针保持不变，供客人会话继续持有）。
    // 会先停掉旧线程、清空压缩/加密/登录/队列状态，再重新登录目标服务器。
    // 返回 false = 旧线程未能及时退出（调用方应放弃本次重连）。
    bool Restart(const std::string& host, int port);

    // 客人 -> 目标：message 已经是客人侧解压后的完整 MC 消息。
    void SendToServer(const std::vector<uint8_t>& message);
    void SendToServer(std::vector<uint8_t>&& message);   // 热路径：直接 move 进队列

    bool Ready() const;             // 目标已下发 StartGame
    bool Lost() const;              // 目标断开/登录失败
    uint32_t ProtocolVersion() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace tanhost
