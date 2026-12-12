// TanGame.h
#pragma once
#include <pybind11/pybind11.h>
#include <memory>
#include <string>
#include <cstdint>
#include <cstddef>
#include <atomic>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <vector>
#include <functional>

namespace py = pybind11;
class WebSocketClient;
class NetherNetConnectInstance;   // 下方 friend：其 send 线程需调用私有的 handleConnectionLost
namespace rtc {
    class PeerConnection;
    class DataChannel;
}

class TanLobbyGameCtx : public std::enable_shared_from_this<TanLobbyGameCtx> {
public:
    using OnDataChannelMessage = std::function<void(const std::vector<uint8_t>&)>;
    using OnDataChannelOpen = std::function<void()>;
    using OnDataChannelClose = std::function<void()>;

    explicit TanLobbyGameCtx(bool disout = false);
    ~TanLobbyGameCtx();
    TanLobbyGameCtx(const TanLobbyGameCtx&) = delete;
    TanLobbyGameCtx& operator=(const TanLobbyGameCtx&) = delete;

    void startUp(const std::string& nethernet_id_to,
        const std::string& nethernet_id_from,
        const std::string& token,
        const std::string& server_ip,
        int server_port,
        uint32_t user_id,
        const std::string& signaling_seed_b64 = std::string(),
        const std::string& signaling_ticket_b64 = std::string());

    void shutdown();

    void setOnDataChannelMessage(OnDataChannelMessage cb);
    void setOnDataChannelOpen(OnDataChannelOpen cb);
    void setOnDataChannelClose(OnDataChannelClose cb);

    bool sendDataChannelMessage(const std::vector<uint8_t>& data);

    // DC 是否可写（原子快查）。发送线程在压缩/签名/加密之前先看这里：
    // DC 一旦关闭，逐 tick 的小包不再白走一遍密码学流水线，也不会每包刷一行
    // 「reliable DC not open」——原实现会一直刷到上层把连接拆掉为止。
    bool isDataChannelOpen() const {
        return m_dc_open.load(std::memory_order_acquire);
    }

    void onDataReceived(const std::string& content, size_t size);
    void onConnection(bool connected);

    static std::shared_ptr<TanLobbyGameCtx> create(bool disout = false);
    static int64_t GetRandomData();

private:
    // send 线程在 sendDataChannelMessage 失败时需按"掉线"处理（与 PC State::Failed、
    // DC onClosed 同一路径）；不把该方法公开，仅授权连接实例访问。
    friend class NetherNetConnectInstance;
    // 信令发送可能失败（未连接 / JSON 异常），返回是否真的发出。
    // 原实现返回 void，调用方无从感知丢弃；而 keepalive 的 Type=0 心跳、
    // PC 的 CONNECTREQUEST/CANDIDATEADD 都是「发不出去就必然超时」的关键信令。
    bool sendControlMessage(int type);
    bool sendSignalingMessage(const std::string& message_payload);
    void startKeepalive();
    void stopKeepalive();
    // Type=2 同时兼任「请给我 TURN 凭据」与「这是 TURN 凭据」两个方向，所以再要
    // 一份新的就是再发一次 Type=2。
    void requestTurnConfig();
    void scheduleTurnCredentialRefresh(int expiration_sec);
    void handleIncomingMessage(const std::string& json_str);
    void handleType2_TurnConfig(const std::string& turn_config_json);
    void handleType1_Signaling(const std::string& from, const std::string& message);
    void setupPeerConnection(const std::string& turn_config_json);

    // 一个「超时看门狗」的描述。4 个阶段的超时线程（WS 连接 / TURN 配置 /
    // CONNECTRESPONSE / WebRTC 连接）此前是 4 份逐行重复的实现，差异只有
    // 超时时长、轮询间隔、完成判据与失败事件名。统一由一个通用实现驱动。
    struct TimeoutWatch {
        const char* what;                                   // 阶段名（日志用）
        int         timeout_ms;                             // 总超时
        int         poll_ms;                                // 轮询间隔
        std::function<bool(const TanLobbyGameCtx&)> done;   // 完成判据
        const char* event_name;                             // 超时时触发的事件
        int         exit_code;                              // 超时时使用的退出码
        // 非空时**替代** doExit：超时只做降级动作、不判失败（TURN 阶段用）。
        std::function<void(TanLobbyGameCtx&)> on_timeout;
        // TURN 阶段置 false：onConnection() 可能早于 startUp() 对 m_running 的存储，
        // 若仍检查 m_running 就会在启动瞬间被静默注销，连接于是永久等待。
        bool        require_running = true;
    };
    // 通用看门狗：向全局 TimeoutWatchService 注册一个周期 step，在该服务唯一的
    // tick 线程上轮询 done()；满足或对象析构 / m_closing / !m_running 即退出；
    // 到点仍未满足则 doExit(event_name, exit_code)。
    // 用 weak_ptr 保证对象析构后自动注销，绝不 join（避免 GIL ABBA 死锁）。
    void runTimeoutWatcher(const TimeoutWatch& watch);

    void startWsConnectTimeout();
    void startTurnConfigTimeout();
    void startConnectResponseTimeout();
    void startWebRtcTimeout();
    void handleConnectionLost();
    void doExit(const char* event_name, int exit_code);

    bool m_disout = false;

    std::atomic<bool> m_received_any{ false };
    std::atomic<bool> m_keepalive_running{ false };
    std::atomic<bool> m_turn_received{ false };
    std::thread m_keepalive_thread;
    // keepalive 线程的节拍等待：stopKeepalive()/shutdown() 经 CV 立即唤醒，
    // 替代旧的固定 2s sleep（关停尾部延迟从最长 2s 降为微秒级；正常 ping
    // 节拍仍以 2s 超时醒来检查，语义不变）。
    std::mutex m_keepalive_cv_mutex;
    std::condition_variable m_keepalive_cv;

    std::string m_nethernet_id_to;
    std::string m_nethernet_id_from;
    std::string m_token;
    std::string m_server_ip;
    int         m_server_port = 0;
    uint32_t    m_user_id = 0;

    // shared_ptr 而非 unique_ptr：发送侧在锁内取一份快照后即可在锁外使用，
    // 不会与 shutdown() 的 reset() 竞争，也不需要在网络写期间持锁。
    std::shared_ptr<WebSocketClient> m_ws_client;
    // 专用于保护 m_ws_client 的锁，**不能**复用 m_signaling_mutex：setupPeerConnection
    // 会持 m_signaling_mutex 调用 libdatachannel，而它的 onLocalDescription 回调（另一线程）
    // 要经 sendSignalingMessage 访问 m_ws_client，共用一把锁就形成「持锁等 rtc / rtc 等锁」的锁环。
    mutable std::mutex  m_ws_mutex;
    // 线程安全地取一份 m_ws_client 快照（锁内拷贝 shared_ptr）。
    // 所有「读 m_ws_client」的地方都必须走它 —— 直接读成员会与
    // shutdown() 的 reset() 形成无同步的 shared_ptr 读改写（撕裂 → UAF）。
    std::shared_ptr<WebSocketClient> wsClientSnapshot() const {
        std::lock_guard<std::mutex> lk(m_ws_mutex);
        return m_ws_client;
    }
    std::shared_ptr<rtc::PeerConnection> m_pc;
    std::shared_ptr<rtc::DataChannel> m_dc_reliable;
    std::shared_ptr<rtc::DataChannel> m_dc_unreliable;
    std::string m_connection_id;
    // mutable：dcReliableSnapshot() 是 const 方法且要加锁（与 m_ws_mutex 同口径）。
    mutable std::mutex  m_signaling_mutex;

    // 线程安全地取一份 m_dc_reliable 快照（锁内拷贝 shared_ptr）。
    // 发送侧（NetherNetConnectInstance 的 send 线程）读它，而 shutdown() 在同一
    // 把锁内 reset() —— 直接读成员是无同步的 shared_ptr 读改写（控制块撕裂 →
    // 双释放/UAF）。拿到快照后在锁外使用是安全的：只要还持有 shared_ptr，
    // reset() 只会让计数减一，对象不会在 send 期间被销毁。
    std::shared_ptr<rtc::DataChannel> dcReliableSnapshot() const {
        std::lock_guard<std::mutex> lk(m_signaling_mutex);
        return m_dc_reliable;
    }

    std::atomic<bool> m_dc_open{ false };
    std::mutex m_callback_mutex;
    OnDataChannelMessage m_on_dc_message;
    OnDataChannelOpen    m_on_dc_open;
    OnDataChannelClose   m_on_dc_close;

    // NetherNet 帧重组。每条 data channel 帧以 1 字节「剩余段数」计数器开头，
    // 递减到 0 的那一帧才算一条完整消息的结尾；只有收到 0 才向上交付。
    std::mutex m_recv_mutex;
    std::vector<uint8_t> m_recv_buf;
    int m_recv_expected = -1;   // 下一个可接受的计数器值，-1 = 空闲

    bool m_initialized = false;
    // 由 startUp() 写、由各看门狗线程读 —— 必须是原子量，
    // 否则是跨线程非同步读写（编译器可将读值缓存到寄存器，导致看门狗不退出）。
    std::atomic<bool> m_running{ false };
    // 代次号：重新排一次 TURN 凭据刷新时递增，旧等待者据此自行退出（否则多次
    // 刷新会并存，各自在到点后重复发 Type=2）。
    std::atomic<uint64_t> m_turn_refresh_gen{ 0 };

    // timeout constants
    static constexpr int WS_CONNECT_TIMEOUT_MS = 10000;
    // 参考客户端（CDS Launcher SignalingClient.cs，CDSProxy 里对应
    // NeteaseNetherNetSignaling）等 TURN 载荷只等 8s，超时后**用空 ICE 列表继续**，
    // 而不是判整个连接失败：host candidate 在同一局域网内仍可连通，正是本地联机场景。
    static constexpr int TURN_CONFIG_TIMEOUT_MS = 8000;
    // 信令心跳周期。参考客户端每 50s 发一次 {"Type":0}（旧实现每 10s ping 一次，
    // 另外还每 2s 忙轮询一次 Type=2 请求）。
    static constexpr int KEEPALIVE_HEARTBEAT_SEC = 50;
    static constexpr int CONNECT_RESPONSE_TIMEOUT_MS = 5000;
    static constexpr int WEBRTC_CONNECT_TIMEOUT_MS = 15000;

    // 对端未声明上限时每段的载荷字节数。原版发 a=max-message-size:262144，
    // 该值约束的是**整帧**，所以一段只能装少 1 字节。计数器是单字节 ⇒ 255 段是硬上限。
    static constexpr size_t DEFAULT_MAX_MESSAGE_SIZE = 262143;
    static constexpr size_t MAX_SEGMENTS = 255;

    // exit codes
    static constexpr int EXIT_CODE_WS_CONNECT = 2;
    static constexpr int EXIT_CODE_WS_TIMEOUT = 3;
    static constexpr int EXIT_CODE_NetherNet_TIMEOUT = 4;
    static constexpr int EXIT_CODE_WS_Invalid_token = 5;
    static constexpr int EXIT_CODE_TURN_TIMEOUT = 6;

    // timeout state
    std::atomic<bool> m_ws_connected{ false };
    std::atomic<bool> m_connect_response_received{ false };
    std::atomic<bool> m_pc_connected{ false };
    std::atomic<bool> m_closing{ false };
    std::atomic<bool> m_connection_lost_reported{ false };

    // 4 个阶段看门狗统一注册到全局 TimeoutWatchService（单条 tick 线程驱动，
    // weak_ptr 自注销），因此不再需要按阶段保存 std::thread 成员 —— 它们此前
    // 只被赋值、从不 join，属于纯占位成员。
};

void register_tan_lobby_game_module();
