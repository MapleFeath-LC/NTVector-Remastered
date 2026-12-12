#pragma once
#include "ConnectInstance.h"
#include "TanGame.h"   // 你的 TanLobbyGameCtx
#include <condition_variable>
#include <mutex>

class NetherNetConnectInstance : public ConnectInstance {
public:
    NetherNetConnectInstance(std::string chain, std::string skindata,
        std::string host_nethernet_id,
        std::string from_nethernet_id,
        std::string md5_token_b64,
        std::string signaling_ip, int signaling_port,
        uint32_t user_id,
        std::string signaling_seed_b64,
        std::string signaling_ticket_b64,
        EVP_PKEY* ec_key, ClientInstance* instance);

    ~NetherNetConnectInstance() override;

    void Connect() override;
    void Disconnect() override;
    int WritePacket(PacketBase& Packet) override;
    int WritePacket(const std::string& Packet) override;
    int WritePacket(const std::vector<uint8_t>& Packet) override;
    // 会话已失效时立即拒绝（语义同上面三个 WritePacket 对 m_send_lost 的判据），
    // 否则整批字节会进入无人消费的 PacketBuffer，写侧要在高水位处空等 500ms。
    int WriteFramedBatch(const uint8_t* framed, size_t size, uint32_t commands) override;

private:
    // 在 DataChannel 上收到数据时调
    void onDataChannelMessage(const std::vector<uint8_t>& data);

    // 发数据用的内部方法：与父类 SendPacket 同样的加密/压缩，但不加 0xFE、不走 RakNet。
    // ctx 以**值**传入：线程体持一份 shared_ptr 副本，故 Disconnect() 里的 reset() 不会在
    // 读侧（sendThread）使用期间释放该对象。
    void sendThread(std::shared_ptr<TanLobbyGameCtx> ctx);

    // NetherNet ctx 持有
    std::shared_ptr<TanLobbyGameCtx> m_nethernet_ctx;

    // NetherNet 连接参数
    std::string m_host_nethernet_id;
    std::string m_from_nethernet_id;
    std::string m_md5_token_b64;
    std::string m_signaling_ip;
    int m_signaling_port;
    uint32_t m_user_id;
    // 官方 Tan Lobby 流程由启动器算好的信令 seed/ticket（标准 Base64）。
    // 为空时 TanLobbyGameCtx 维持旧的「从 token 现场派生」行为。
    std::string m_signaling_seed_b64;
    std::string m_signaling_ticket_b64;

    // 收到 DataChannel onOpen 后开始走握手
    std::atomic<bool> m_dc_opened{ false };
    // 会话已判定失效（DC 关闭 / 发送失败 / 主动断开）。置位后 WritePacket 立即返回 -1：
    // 包不再进入无人消费的 PacketBuffer，避免写侧在高水位处按 500ms 超时空等
    // （调用方可能是主 tick 或持 GIL 的 Python 线程，会直接变成卡顿）。
    // 注意：这是 NetherNet 自己的标志，与基类 RakNet 的 m_transport_lost（私有）无关。
    std::atomic<bool> m_send_lost{ false };
    // 会话代号：Connect/Disconnect 各推进一次。libdatachannel 的 open/close 回调
    // 可能在上一个会话被 shutdown 之后才投递，若不加代次过滤，旧回调会把新会话的
    // m_dc_opened 改成错误值（旧 close 让新会话停发，旧 open 让新会话误判可写）。
    std::atomic<uint64_t> m_session_id{ 0 };
    // 打开事件的唤醒通道：sendThread 用 CV 等待「DC 打开或连接断开」，
    // 替代旧的 2ms 轮询（握手阶段最多白等 2ms，且空闲空转）。
    std::mutex m_dc_open_mutex;
    std::condition_variable m_dc_open_cv;

    std::thread m_send_thread_nn;
};
