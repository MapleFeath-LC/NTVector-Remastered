#include "Network/TanBridgeTarget.h"

#include "Network/TanHostUtil.h"
#include "Core/LoginAuth.h"
#include "Core/Logger.h"
#include "Crypto/AES_GCM.h"
#include "Crypto/Base64Cpp.h"
#include "Crypto/ECC.h"
#include "Crypto/EasyUtils.h"
#include "Crypto/PacketCompression.h"
#include "Crypto/ZlibStreamCompressor.h"
#include "Packets/ClientCacheStatus.h"
#include "Packets/LoginPacket.h"
#include "Packets/NetworkSettings.h"
#include "Packets/ResourcePackClientResponse.h"

#include <MessageIdentifiers.h>
#include <RakPeer.h>
#include <RakPeerInterface.h>
#include <RakNetTypes.h>
#include <RakSleep.h>
#include <json/json.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

// 全局协议号（application.cpp 定义）。桥接登录按客人实际协议设置，日志也用到这里。
extern unsigned int MinecraftBedrockProtocolVersion;

namespace tanhost {

struct BridgeTargetSession::Impl {
public:
    // 目标服务器 -> 客人：message 是「varint 长度 + 包体」的完整 MC 消息，
    // 由 HostServer 用客人侧的压缩流（不加密）写回。
    using PacketSink = std::function<bool(std::vector<uint8_t>&& message)>;

    Impl(std::string host, int port, std::string player_name,
                        std::string skin_data, std::string label, uint32_t protocol_version,
                        PacketSink sink)
        : host_(std::move(host)), port_(port),
          player_name_(std::move(player_name)), skin_data_(std::move(skin_data)),
          label_(std::move(label)), protocol_(protocol_version), sink_(std::move(sink)) {
        // 预连接路径先建会话、后从客人 Login 拿身份；带显示名的构造视为已有登录信息。
        have_credentials_ = !player_name_.empty();
    }

    // 预连接路径：客人 Login 解析出显示名/皮肤后补上。目标线程下一轮循环会发 Login。
    void SetLoginInfo(std::string player_name, std::string skin_data) {
        {
            std::lock_guard<std::mutex> lk(login_mu_);
            if (login_started_.load(std::memory_order_acquire)) return;
            player_name_ = std::move(player_name);
            skin_data_ = std::move(skin_data);
            have_credentials_ = true;
        }
        queue_cv_.notify_all();   // 目标线程可能正等在 1ms 轮询上：立即唤醒
    }

    // 假世界过渡：客人先进本地假世界，目标玩法包在闸门到期前先攒着，到期后按序放行。
    // 由客人会话线程设置、目标线程读取，所以用原子时间戳（0 = 不拦截）。
    static int64_t MsNow() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            Clock::now().time_since_epoch()).count();
    }

    // 进入世界后的转发延迟（StartGame 立即下发，后续包延迟放行）。
    void SetPostStartDelay(int64_t delay_ms) {
        post_start_delay_ms_.store(delay_ms > 0 ? delay_ms : 0, std::memory_order_release);
    }

    // 手动模式：StartGame 后挂起后续数据。
    void SetPostStartHold(bool hold) {
        post_start_hold_.store(hold, std::memory_order_release);
    }

    // 立即放行挂起的数据（由客人会话线程调用；实际冲刷在目标线程下一轮循环完成）。
    void OpenForwardGate() {
        force_open_.store(true, std::memory_order_release);
        gate_deadline_ms_.store(0, std::memory_order_release);
        queue_cv_.notify_all();
    }

    // 玩家真正进入世界（113）：自动模式从现在开始计时，手动模式继续挂起。
    void NotifyPlayerEnteredWorld() {
        if (world_entered_.exchange(true, std::memory_order_acq_rel)) return;
        if (force_open_.load(std::memory_order_acquire)) {
            gate_deadline_ms_.store(0, std::memory_order_release);
            LOG(LOG_INFO, "[TanHost] 目标[", label_,
                "] 玩家已进入世界（已手动放行，直接转发）");
        }
        else if (post_start_hold_.load(std::memory_order_acquire)) {
            gate_deadline_ms_.store(INT64_MAX, std::memory_order_release);
            LOG(LOG_INFO, "[TanHost] 目标[", label_,
                "] 玩家已进入世界，后续数据挂起（等待手动开始转发）");
        }
        else {
            const int64_t delay = post_start_delay_ms_.load(std::memory_order_acquire);
            gate_deadline_ms_.store(delay > 0 ? MsNow() + delay : 0,
                                    std::memory_order_release);
            LOG(LOG_INFO, "[TanHost] 目标[", label_, "] 玩家已进入世界，开始等待 ",
                delay, "ms 后转发后续数据");
        }
        queue_cv_.notify_all();
    }

    // 重连：停线程 -> 清空会话状态 -> 用新地址重新 Start。
    // 对象指针保持不变（客人会话继续持有），避免控制线程替换 st->target 的竞争。
    bool Restart(std::string host, int port) {
        Stop();   // 幂等；join 三个工作线程
        host_ = std::move(host);
        port_ = port;

        {
            std::lock_guard<std::mutex> lk(queue_mutex_);
            queue_.clear();
            dropped_ = 0;
        }
        {
            std::lock_guard<std::mutex> lk(down_mutex_);
            down_queue_.clear();
            down_bytes_ = 0;
            down_running_ = false;
        }
        queue_cv_.notify_all();
        down_cv_.notify_all();

        // Stop 之后没有线程在跑，下面的目标线程独占状态可以安全重置。
        server_ = SLNet::UNASSIGNED_SYSTEM_ADDRESS;
        login_.reset();
        algo_.reset();
        compression_ = false;
        network_ready_ = false;
        login_deadline_ = {};
        secure_ = false;
        session_key_.clear();
        forward_.clear();
        send_cipher_.reset();
        recv_cipher_.reset();
        send_num_ = 0;
        recv_num_ = 0;
        down_trace_ = 0;
        gate_deadline_ms_.store(0, std::memory_order_release);
        gated_.clear();
        gated_bytes_ = 0;
        force_open_.store(false, std::memory_order_release);
        world_entered_.store(false, std::memory_order_release);
        hold_since_ms_.store(0, std::memory_order_release);

        // 会话状态复位；登录身份（player_name_/skin_data_）保留，由 SetLoginInfo 更新。
        running_.store(false, std::memory_order_release);
        lost_.store(false, std::memory_order_release);
        ready_.store(false, std::memory_order_release);
        launched_.store(false, std::memory_order_release);
        login_started_.store(false, std::memory_order_release);

        LOG(LOG_INFO, "[TanHost] 目标[", label_, "] 重连到 ", host_, ":", port_);
        Start();
        return true;
    }

    ~Impl() { Stop(); }

    void Start() {
        // 幂等：同一个客人只允许一条目标会话。
        bool expected = false;
        if (!launched_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) return;
        LOG(LOG_INFO, "[TanHost] 目标[", label_, "] 启动目标会话 ", host_, ":", port_,
            "（客人协议 ", protocol_, "）");
        running_.store(true, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lk(down_mutex_);
            down_running_ = true;
        }
        down_thread_ = std::thread([this] { DownThreadMain(); });
        up_thread_ = std::thread([this] { UpThreadMain(); });
        thread_ = std::thread([this] { ThreadMain(); });
    }

    void Stop() {
        RequestStop();
        if (thread_.joinable()) thread_.join();
        if (up_thread_.joinable()) up_thread_.join();
        if (down_thread_.joinable()) down_thread_.join();
    }

    // 只置标志、不 join：libdatachannel 回调线程里调用 Stop() 可能与本线程的
    // dc->send 互等。由 TickLoop/析构在非网络线程上做真正的 join。
    void RequestStop() {
        running_.store(false, std::memory_order_release);
        queue_cv_.notify_all();
        {
            std::lock_guard<std::mutex> lk(down_mutex_);
            down_running_ = false;
        }
        down_cv_.notify_all();
    }

    /**
     * 下行发送线程：压缩 + dc->send 只在这里做。
     *
     * <p>若放在 RakNet 收包线程里，一旦 SCTP/压缩变慢，线程就停止调用
     * {@code peer_->Receive()}，目标端的发送窗口和 ACK 全部堵死，表现为
     * “前面的包没发完、后面的包发不出去”。独立线程后收包线程始终在线。</p>
     */
    void DownThreadMain() {
        while (true) {
            std::vector<uint8_t> message;
            {
                std::unique_lock<std::mutex> lk(down_mutex_);
                down_cv_.wait(lk, [this] {
                    return !down_running_ || !down_queue_.empty();
                });
                if (down_queue_.empty()) {
                    if (!down_running_) break;
                    continue;
                }
                message = std::move(down_queue_.front());
                down_queue_.pop_front();
                down_bytes_ -= message.size();
            }
            // 唤醒可能在等空间的收包线程。
            down_cv_.notify_all();
            if (!sink_ || !sink_(std::move(message))) {
                ++down_fail_;
                if (down_fail_ == 1 || (down_fail_ % 100) == 0) {
                    LOG(LOG_WARN, "[TanHost] 目标[", label_,
                        "] 下行写回客人失败，累计 ", down_fail_, " 条");
                }
            }
            else {
                ++down_msgs_;
            }
        }
    }

    // 客人 -> 目标：message 已经是客人侧解压后的完整 MC 消息（varint 长度 + 包体）。
    void SendToServer(const std::vector<uint8_t>& message) { PushToQueue(message); }
    void SendToServer(std::vector<uint8_t>&& message) { PushToQueue(std::move(message)); }

    // 目标已下发 StartGame：之后才允许把客人的玩法包转发过去。
    bool Ready() const { return ready_.load(std::memory_order_acquire); }
    bool Lost() const { return lost_.load(std::memory_order_acquire); }
    // 目标会话使用的协议号（= 客人实际协议；两者必须一致，否则包布局不同）。
    uint32_t ProtocolVersion() const { return protocol_; }

private:
    static constexpr size_t kMaxQueued = 4096;

    // 入队收口：const& 与 && 两个入口共用，避免复制两份溢出处理。
    void PushToQueue(std::vector<uint8_t> message) {
        {
            std::unique_lock<std::mutex> lk(queue_mutex_);
            // 不再丢最旧消息（那会静默丢失客人的输入）：队列满时给发送方反压，
            // 由独立的上行线程继续排空。
            queue_cv_.wait(lk, [this] {
                return !running_.load(std::memory_order_acquire)
                    || queue_.size() < kMaxQueued;
            });
            if (!running_.load(std::memory_order_acquire)) return;
            queue_.push_back(std::move(message));
        }
        queue_cv_.notify_all();
    }

    /**
     * 上行发送线程：目标方向的压缩 + 加密 + RakNet Send 只在这里做。
     * 和下行同理，避免压缩/发送阻塞负责 {@code peer_->Receive()} 的收包线程。
     */
    void UpThreadMain() {
        while (true) {
            std::deque<std::vector<uint8_t>> out;
            {
                std::unique_lock<std::mutex> lk(queue_mutex_);
                queue_cv_.wait(lk, [this] {
                    return !running_.load(std::memory_order_acquire) || !queue_.empty();
                });
                if (queue_.empty()) {
                    if (!running_.load(std::memory_order_acquire)) break;
                    continue;
                }
                out.swap(queue_);
            }
            queue_cv_.notify_all();   // 唤醒可能在等空间的客人线程
            for (auto& message : out) {
                if (!SendMessage(std::move(message), true, true)) {
                    ++up_fail_;
                    if (up_fail_ == 1 || (up_fail_ % 100) == 0) {
                        LOG(LOG_WARN, "[TanHost] 目标[", label_,
                            "] 上行发送失败，累计 ", up_fail_, " 条");
                    }
                }
                else {
                    ++up_msgs_;
                }
            }
        }
    }

    // 一个「id + payload」包体；外层再套 varint 长度 —— 与客人侧消息格式一致。
    static void AppendPacket(std::vector<uint8_t>& message, uint32_t id,
                             const std::vector<uint8_t>& payload) {
        std::vector<uint8_t> content;
        AppendVarUInt(content, id);
        content.insert(content.end(), payload.begin(), payload.end());
        WrapContent(message, content);
    }

    static void WrapContent(std::vector<uint8_t>& message, const std::vector<uint8_t>& content) {
        AppendVarUInt(message, (uint32_t)content.size());
        message.insert(message.end(), content.begin(), content.end());
    }

    // 把源消息里的一个完整包（body_start..body_end = 包体，含 id）追加到转发批次。
    static void AppendForward(std::vector<uint8_t>& out, const std::vector<uint8_t>& src,
                              size_t body_start, size_t body_end) {
        AppendVarUInt(out, (uint32_t)(body_end - body_start));
        out.insert(out.end(), src.begin() + (std::ptrdiff_t)body_start,
                   src.begin() + (std::ptrdiff_t)body_end);
    }

    /**
     * 预连接模式下，RakNet 建连/NetworkSettings 与客人的登录往返并行进行；
     * 客人的显示名/皮肤（Login 里的 clientData）到了之后才生成登录链并发送 Login。
     * 只在目标线程调用 —— 登录链生成（EC 密钥 + 自签）不占用客人的回调线程。
     */
    void TrySendLogin() {
        if (login_started_.load(std::memory_order_acquire) || !network_ready_) return;
        std::string name, skin;
        {
            std::lock_guard<std::mutex> lk(login_mu_);
            if (!have_credentials_) return;
            name = player_name_;
            skin = skin_data_;
        }
        // 自签登录链：不调 HTTP，也不依赖房主账号；每个客人一份独立密钥。
        login_ = std::make_unique<LoginSession>(LoginAuth::LoginLocal(
            name, "bridge-" + label_, skin));
        if (!login_->valid()) {
            LOG(LOG_ERROR, "[TanHost] 目标[", label_, "] LoginLocal 失败（无法生成自签登录链）");
            MarkLost("login local failed");
            return;
        }
        login_started_.store(true, std::memory_order_release);
        SendLogin();
    }

    void ThreadMain() {
        const auto started_at = Clock::now();
        peer_ = new SLNet::RakPeer();
        SLNet::SocketDescriptor sd;
        if (peer_->Startup(1, &sd, 1) != SLNet::RAKNET_STARTED) {
            LOG(LOG_ERROR, "[TanHost] 目标[", label_, "] RakNet Startup 失败（目标 ",
                host_, ":", port_, "）");
            MarkLost("raknet startup failed");
            delete peer_; peer_ = nullptr;
            return;
        }
        peer_->SetMaximumIncomingConnections(0);
        peer_->SetOccasionalPing(true);
        const SLNet::ConnectionAttemptResult cr =
            peer_->Connect(host_.c_str(), (unsigned short)port_, nullptr, 0);
        if (cr != SLNet::CONNECTION_ATTEMPT_STARTED) {
            LOG(LOG_ERROR, "[TanHost] 目标[", label_, "] Connect 失败 result=", (int)cr,
                "（目标 ", host_, ":", port_, "）");
            MarkLost("connect failed");
            peer_->Shutdown(200); delete peer_; peer_ = nullptr;
            return;
        }

        bool connected = false;
        // 收包缓冲按线程复用：每个目标会话一个线程，稳态下不再每包一次分配。
        thread_local std::vector<uint8_t> t_data;
        while (running_.load(std::memory_order_acquire)) {
            bool got_packet = false;
            for (SLNet::Packet* p = peer_->Receive(); p; p = peer_->Receive()) {
                got_packet = true;
                if (p->length == 0) { peer_->DeallocatePacket(p); continue; }
                switch (p->data[0]) {
                case ID_CONNECTION_REQUEST_ACCEPTED: {
                    server_ = p->systemAddress;
                    connected = true;
                    peer_->SetTimeoutTime(30000, server_);
                    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        Clock::now() - started_at).count();
                    LOG(LOG_INFO, "[TanHost] 目标[", label_, "] 已连接 ", host_, ":", port_,
                        " addr=", p->systemAddress.ToString(true),
                        " 建连耗时=", (long long)ms, "ms");
                    SendRequestNetworkSettings();
                    break;
                }
                case ID_DISCONNECTION_NOTIFICATION:
                case ID_CONNECTION_LOST:
                case ID_CONNECTION_ATTEMPT_FAILED: {
                    const char* what =
                        p->data[0] == ID_DISCONNECTION_NOTIFICATION ? "disconnection notification" :
                        (p->data[0] == ID_CONNECTION_LOST ? "connection lost" : "attempt failed");
                    LOG(LOG_WARN, "[TanHost] 目标[", label_, "] 断开（", what, "）: ",
                        host_, ":", port_);
                    MarkLost(what);
                    break;
                }
                default:
                    if (p->data[0] == 0xFE && p->length >= 2) {
                        t_data.assign(reinterpret_cast<const uint8_t*>(p->data) + 1,
                                      reinterpret_cast<const uint8_t*>(p->data) + p->length);
                        HandleGamePacket(t_data);
                    }
                    break;
                }
                peer_->DeallocatePacket(p);
            }
            // 本次 RakNet 批量已全部解析完：把积累的下行包合并成尽量少的消息写回客人，
            // 避免 /help 这类大量小包逐条调用 dc->send，阻塞目标线程的收包。
            FlushForward();
            MaybeFlushGated();   // 假世界过渡到期：把攒着的真世界数据按序放行

            // 客人 Login 信息可能在收包/等待期间到达：立刻发往目标，不等下一次轮询。
            TrySendLogin();

            // 目标登录超时（例如登录链被拒绝但服务端没有回 Disconnect）。
            // 只在真正发出 Login 之后才计时：预连接会比客人 Login 早几百毫秒建好链路。
            if (connected && login_started_.load(std::memory_order_acquire)
                && !Ready() && Clock::now() > login_deadline_) {
                LOG(LOG_ERROR, "[TanHost] 目标[", label_, "] 登录超时（20s 未收到 StartGame）");
                MarkLost("login timeout");
            }

            // 上行消息由 UpThreadMain 独立发送，收包线程不再做压缩/Send。
            if (!got_packet) {
                // 无包时最多等 1ms 继续轮询；有断连标记则立即退出。
                std::unique_lock<std::mutex> lk(queue_mutex_);
                queue_cv_.wait_for(lk, std::chrono::milliseconds(1), [this] {
                    return !running_.load(std::memory_order_acquire);
                });
            }
        }

        MarkLost("stopped");
        LOG(LOG_NETWORK, "[TanHost] 目标[", label_, "] 会话结束：上行 ", up_msgs_.load(),
            " 条，下行 ", down_msgs_.load(), " 条，上行失败 ", up_fail_.load(), " 条，下行失败 ",
            down_fail_.load(), " 条");
        peer_->Shutdown(200);
        delete peer_; peer_ = nullptr;
    }

    void MarkLost(const char* reason) {
        lost_.store(true, std::memory_order_release);
        running_.store(false, std::memory_order_release);
    }

    // ---- 目标 -> 桥：解密/解压后按包分发；登录阶段的包在本地处理，其余转给客人。
    void HandleGamePacket(std::vector<uint8_t>& data) {
        if (secure_) {
            if (!recv_cipher_ || session_key_.empty()) {
                LOG(LOG_ERROR, "[TanHost] 目标[", label_, "] 已加密但接收密钥缺失");
                return;
            }
            if (!recv_cipher_->decrypt(data)) {
                LOG(LOG_WARN, "[TanHost] 目标[", label_, "] 解密失败，bytes=", data.size());
                return;
            }
            if (data.size() < 8) {
                LOG(LOG_WARN, "[TanHost] 目标[", label_, "] 解密后不足 8 字节签名");
                return;
            }
            uint8_t got[8];
            std::memcpy(got, data.data() + data.size() - 8, 8);
            data.resize(data.size() - 8);
            uint8_t want[8];
            if (!ComputeGcmSign(data, session_key_, recv_num_, want) ||
                std::memcmp(got, want, 8) != 0) {
                LOG(LOG_WARN, "[TanHost] 目标[", label_, "] 入向 GCM 校验失败 counter=",
                    recv_num_);
                return;
            }
            ++recv_num_;
        }
        if (compression_ && algo_) {
            // thread_local：每个目标会话一个收包线程，复用解压缓冲，稳态零分配。
            thread_local std::vector<uint8_t> out;
            out.clear();
            if (!algo_->DecompressInto(data, out)) {
                LOG(LOG_WARN, "[TanHost] 目标[", label_, "] 解压失败，bytes=", data.size());
                return;
            }
            data.swap(out);
        }

        // 同一个成员缓冲跨越多次 HandleGamePacket，把“本次 RakNet 批量收到的所有包”
        // 合并进尽量少的 NetherNet 消息（/help 这类大量小包的关键优化）。
        constexpr size_t kMaxForwardBatch = 32 * 1024;
        auto forward_packet = [&](size_t b, size_t e) {
            const size_t need = (e - b) + 5;
            if (!forward_.empty() && forward_.size() + need > kMaxForwardBatch) FlushForward();
            AppendForward(forward_, data, b, e);
            if (forward_.size() >= kMaxForwardBatch) FlushForward();
        };
        // 进入世界所需的控制包（PlayStatus(3) / ChunkRadiusUpdated）不受延迟闸门影响：
        // 先让客户端真正进入世界，之后区块等世界数据才按模式开始转发。
        auto bypass_packet = [&](size_t b, size_t e) {
            FlushForward();   // 已攒的包仍按闸门规则处理
            std::vector<uint8_t> message;
            AppendForward(message, data, b, e);
            PushDown(std::move(message));
        };
        size_t pos = 0;
        while (pos < data.size()) {
            uint32_t len = 0;
            if (!ReadVarUInt(data, pos, &len)) break;
            if (len == 0 || pos + len > data.size()) {
                LOG(LOG_WARN, "[TanHost] 目标[", label_, "] 消息内包长度非法 len=", len);
                break;
            }
            const size_t body_start = pos;
            const size_t body_end = pos + len;
            size_t id_pos = pos;
            uint32_t id = 0;
            if (!ReadVarUInt(data, id_pos, &id)) { pos = body_end; continue; }
            const size_t payload_pos = id_pos;
            const size_t payload_len = body_end - payload_pos;

            switch (id) {
            case 143: {   // NetworkSettings：配置压缩；客人登录信息已到则立即发 Login
                NetworkSettings ns;
                std::vector<unsigned char> payload(
                    data.begin() + (std::ptrdiff_t)payload_pos,
                    data.begin() + (std::ptrdiff_t)body_end);
                ns.Deserializ(payload);
                InitCompression(ns.CompressionThreshold, ns.CompressionAlgorithm);
                network_ready_ = true;
                TrySendLogin();
                break;
            }
            case 3:       // ServerToClientHandshake：本地终结加密
                HandleServerToClientHandshake(data, payload_pos, body_end);
                break;
            case 2: {     // PlayStatus
                uint32_t status = 0;
                if (payload_len >= 4) {
                    const uint8_t* q = data.data() + payload_pos;
                    status = ((uint32_t)q[0] << 24) | ((uint32_t)q[1] << 16) |
                             ((uint32_t)q[2] << 8) | (uint32_t)q[3];
                }
                if (status == 0) {
                    SendClientCacheStatus();
                }
                else if (status == 3) {
                    // PlayerSpawn：本例中由上游提供（桥接模式房主不接管 69），必须放行。
                    bypass_packet(body_start, body_end);
                }
                else {
                    // 失败状态由客人 UI 呈现。
                    forward_packet(body_start, body_end);
                }
                break;
            }
            case 70:      // ChunkRadiusUpdated：客人出生依赖它，放行
                bypass_packet(body_start, body_end);
                break;
            case 6:       // ResourcePacksInfo -> HaveAllPacks
                SendResourcePackResponse(3);
                break;
            case 7:       // ResourcePackStack -> Completed
                SendResourcePackResponse(4);
                break;
            case 5:       // Disconnect：转给客人并结束会话
                forward_packet(body_start, body_end);
                LOG(LOG_WARN, "[TanHost] 目标[", label_, "] 下发 Disconnect，bytes=", payload_len);
                lost_.store(true, std::memory_order_release);
                running_.store(false, std::memory_order_release);
                break;
            case 11: {    // StartGame：转发上游世界
                ready_.store(true, std::memory_order_release);
                forward_packet(body_start, body_end);
                FlushForward();
                world_entered_.store(true, std::memory_order_release);
                break;
            }
            default:
                if (ready_.load(std::memory_order_acquire)) {
                    forward_packet(body_start, body_end);
                }
                else {
                    LOG(LOG_VERBOSE, "[TanHost] 目标[", label_,
                        "] 登录阶段丢弃包 id=", id, " size=", payload_len);
                }
                break;
            }
            // 前 30 个玩法包的 ID/长度落盘：客户端异常断开时可定位它收到了什么。
            if (ready_.load(std::memory_order_acquire) && down_trace_ < 30) {
                ++down_trace_;
                AppendBridgeLog("[Down] " + label_ + " id=" + std::to_string(id) +
                                " len=" + std::to_string(len));
            }
            pos = body_end;
        }
    }

    /** 把一条合并消息放入下行队列（有界，满了给收包线程反压）。 */
    void PushDown(std::vector<uint8_t> message) {
        std::unique_lock<std::mutex> lk(down_mutex_);
        down_cv_.wait(lk, [this, &message] {
            return !down_running_ || down_bytes_ + message.size() <= kMaxDownQueueBytes;
        });
        if (!down_running_) return;
        down_bytes_ += message.size();
        down_queue_.push_back(std::move(message));
        lk.unlock();
        down_cv_.notify_all();
    }

    /** 把当前积累的下行包一次性写回客人；由接收循环在每次 RakNet 批量收完后调用。 */
    void FlushForward() {
        if (forward_.empty()) return;
        std::vector<uint8_t> message;
        message.swap(forward_);

        // 假世界闸门：目标 -> 客人的玩法包先按序攒着，等客人加载完假世界再放行。
        const int64_t deadline = gate_deadline_ms_.load(std::memory_order_acquire);
        if (deadline != 0 && MsNow() < deadline) {
            gated_bytes_ += message.size();
            gated_.push_back(std::move(message));
            // 超过上限（例如目标一次性下发大量区块）：提前开闸，避免无限占内存。
            if (gated_bytes_ > kMaxGateBytes) FlushGatedNow();
            return;
        }
        PushDown(std::move(message));
    }

    /** 闸门到期（或闸门被撤销/超限）时，把攒下的下行消息按原顺序放行。 */
    void FlushGatedNow() {
        gate_deadline_ms_.store(0, std::memory_order_release);
        // 合并相邻消息再入下行队列：减少锁/唤醒/dc->send 次数（世界加载时的区块洪峰）。
        constexpr size_t kMergeLimit = 64 * 1024;
        while (!gated_.empty()) {
            std::vector<uint8_t> merged = std::move(gated_.front());
            gated_.pop_front();
            gated_bytes_ -= merged.size();
            while (!gated_.empty() && merged.size() < kMergeLimit) {
                std::vector<uint8_t>& next = gated_.front();
                if (merged.size() + next.size() > kMergeLimit) break;
                merged.insert(merged.end(), next.begin(), next.end());
                gated_bytes_ -= next.size();
                gated_.pop_front();
            }
            PushDown(std::move(merged));
        }
    }

    /** 接收循环每轮调用：闸门到期就把攒着的包放出去。 */
    void MaybeFlushGated() {
        if (gated_.empty()) return;
        const int64_t deadline = gate_deadline_ms_.load(std::memory_order_acquire);
        const int64_t now = MsNow();
        if (deadline == INT64_MAX) {
            // 兜底：自动模式下客户端迟迟没有发 113（进入世界确认），
            // 10 秒后按配置的等待时间开始转发，避免世界一直不加载。
            if (post_start_hold_.load(std::memory_order_acquire)) return;
            const int64_t since = hold_since_ms_.load(std::memory_order_acquire);
            if (since <= 0 || now - since < 10000) return;
            const int64_t delay = post_start_delay_ms_.load(std::memory_order_acquire);
            gate_deadline_ms_.store(delay > 0 ? now + delay : 0, std::memory_order_release);
            if (delay > 0) return;
        }
        else if (deadline != 0 && now < deadline) {
            return;
        }
        FlushGatedNow();
    }

    void InitCompression(uint16_t threshold, uint16_t algo_id) {
        switch (algo_id) {
        case 0:       algo_ = std::make_unique<ZlibCompress>(); break;
        case 1:       algo_ = std::make_unique<SnappyCompress>(); break;
        case 2:       algo_ = std::make_unique<ZlibStreamCompressor>(); break;
        case 0xffff:  algo_ = std::make_unique<NoneCompress>(); break;
        default:
            LOG(LOG_WARN, "[TanHost] 目标[", label_, "] 未知压缩算法 ", algo_id,
                "，按 Flate 兜底");
            algo_ = std::make_unique<ZlibCompress>();
            break;
        }
        compression_ = true;
        LOG(LOG_INFO, "[TanHost] 目标[", label_, "] NetworkSettings: threshold=", threshold,
            " algo=", algo_id);
    }

    void SendRequestNetworkSettings() {
        // 必须用客人实际协议：目标服务器会按这个版本序列化它之后下发的所有包。
        const uint32_t proto = protocol_;
        std::vector<uint8_t> payload;
        payload.push_back((uint8_t)((proto >> 24) & 0xFF));
        payload.push_back((uint8_t)((proto >> 16) & 0xFF));
        payload.push_back((uint8_t)((proto >> 8) & 0xFF));
        payload.push_back((uint8_t)(proto & 0xFF));
        if (!SendPacket(193, payload, false, false)) {
            MarkLost("send request-network-settings failed");
        }
    }

    void SendLogin() {
        LoginPacket lp;
        lp.ProtocolVersion = protocol_;
        lp.chain = login_->chain;
        lp.skindata = login_->skinJwt;
        const std::vector<uint8_t> content = lp.Serializ();   // id + payload
        std::vector<uint8_t> message;
        WrapContent(message, content);
        if (!SendMessage(std::move(message), true, false)) {
            LOG(LOG_ERROR, "[TanHost] 目标[", label_, "] Login 发送失败");
            MarkLost("send login failed");
            return;
        }
        LOG(LOG_INFO, "[TanHost] 目标[", label_, "] -> Login protocol=", protocol_,
            " chain=", lp.chain.size(), " skin=", lp.skindata.size(), " bytes");
        login_deadline_ = Clock::now() + std::chrono::seconds(20);   // 从真正发 Login 起计时
    }

    void HandleServerToClientHandshake(const std::vector<uint8_t>& data, size_t begin, size_t end) {
        size_t p = begin;
        uint32_t len = 0;
        if (!ReadVarUInt(data, p, &len) || len == 0 || p + len > end) {
            LOG(LOG_ERROR, "[TanHost] 目标[", label_, "] 握手包 JWT 长度非法");
            MarkLost("bad handshake");
            return;
        }
        const std::string jwt(data.begin() + (std::ptrdiff_t)p,
                              data.begin() + (std::ptrdiff_t)(p + len));
        std::string header_b64, payload_b64, sig_b64;
        if (!Easy::split_jwt(jwt, header_b64, payload_b64, sig_b64)) {
            LOG(LOG_ERROR, "[TanHost] 目标[", label_, "] 握手 JWT 格式非法");
            MarkLost("bad handshake jwt");
            return;
        }
        const std::string header = Base64Cpp::base64_decode(Easy::base64url_decode_s(header_b64));
        const std::string payload = Base64Cpp::base64_decode(Easy::base64url_decode_s(payload_b64));
        Json::Value hroot, proot;
        Json::Reader reader;
        reader.parse(header, hroot);
        reader.parse(payload, proot);
        std::string x5u = hroot["x5u"].asString();
        const std::string salt_raw = Base64Cpp::base64_decode(proot["salt"].asString());
        if (x5u.empty() || salt_raw.size() < 16) {
            LOG(LOG_ERROR, "[TanHost] 目标[", label_, "] 握手字段缺失（x5u/salt）");
            MarkLost("bad handshake fields");
            return;
        }
        const std::string salt = salt_raw.substr(0, 16);

        x5u = Easy::convertToPEM(x5u);
        EVP_PKEY* peer_key = ECC::wrap_ec_public_key_safe(ECC::load_ec_public_key_from_pem(x5u));
        if (!peer_key) {
            LOG(LOG_ERROR, "[TanHost] 目标[", label_, "] 无法加载服务端公钥");
            MarkLost("bad server key");
            return;
        }
        std::vector<unsigned char> shared;
        if (!ECC::derive_shared_secret_safe(login_->getECKey(), peer_key, shared)) {
            EVP_PKEY_free(peer_key);
            LOG(LOG_ERROR, "[TanHost] 目标[", label_, "] ECDH 失败");
            MarkLost("ecdh failed");
            return;
        }
        EVP_PKEY_free(peer_key);
        const std::string secret(shared.begin(), shared.end());
        if (salt.size() + secret.size() != 0x40) {
            LOG(LOG_ERROR, "[TanHost] 目标[", label_, "] salt+secret 长度异常 ",
                salt.size() + secret.size());
            MarkLost("bad secret length");
            return;
        }
        const std::string material = salt + secret;
        unsigned char hash[32];
        if (!calculate_sha256(material.data(), 0x40, hash)) {
            LOG(LOG_ERROR, "[TanHost] 目标[", label_, "] 会话密钥派生失败");
            MarkLost("sha256 failed");
            return;
        }
        session_key_.assign(hash, hash + 32);

        std::vector<uint8_t> key(session_key_.begin(), session_key_.end());
        std::vector<uint8_t> iv(key.begin(), key.begin() + 12);
        iv.push_back(0x00); iv.push_back(0x00); iv.push_back(0x00); iv.push_back(0x02);
        send_cipher_ = std::make_unique<AesGcm>(key, iv, false);
        recv_cipher_ = std::make_unique<AesGcm>(key, iv, true);
        secure_ = true;
        LOG(LOG_INFO, "[TanHost] 目标[", label_, "] 握手完成（P-384 ECDH），已切换加密");

        // 与 ConnectInstance 一致：握手应答本身已属于「压缩 + 加密」通道。
        // 只加密不压缩会被目标服务器判为解压失败，登录流程会停在这里。
        if (!SendPacket(4, {}, true, true)) {
            LOG(LOG_ERROR, "[TanHost] 目标[", label_, "] ClientToServerHandshake 发送失败");
            MarkLost("send handshake response failed");
        }
    }

    void SendClientCacheStatus() {
        ClientCacheStatus pkt;
        pkt.Enabled = true;
        const std::vector<uint8_t> content = pkt.Serializ();
        std::vector<uint8_t> message;
        WrapContent(message, content);
        if (!SendMessage(std::move(message), true, true)) {
            LOG(LOG_WARN, "[TanHost] 目标[", label_, "] ClientCacheStatus 发送失败");
        }
    }

    void SendResourcePackResponse(uint8_t status) {
        ResourcePackClientResponse pkt;
        pkt.Response = (char)status;
        const std::vector<uint8_t> content = pkt.Serializ();
        std::vector<uint8_t> message;
        WrapContent(message, content);
        if (!SendMessage(std::move(message), true, true)) {
            LOG(LOG_WARN, "[TanHost] 目标[", label_, "] ResourcePackClientResponse(",
                (int)status, ") 发送失败");
        }
        else {
            LOG(LOG_INFO, "[TanHost] 目标[", label_, "] -> ResourcePackClientResponse(",
                (int)status, ")");
        }
    }

    bool SendPacket(uint32_t id, const std::vector<uint8_t>& payload,
                    bool allow_compress, bool allow_encrypt) {
        std::vector<uint8_t> message;
        AppendPacket(message, id, payload);
        return SendMessage(std::move(message), allow_compress, allow_encrypt);
    }

    // message = 完整 MC 消息（varint 长度 + 包体）；按目标的压缩/加密状态发送。
    // 上行线程与登录阶段的目标线程共用压缩/加密流，必须串行化。
    bool SendMessage(std::vector<uint8_t> message, bool allow_compress, bool allow_encrypt) {
        std::lock_guard<std::mutex> send_lock(send_message_mutex_);
        if (!peer_ || server_ == SLNet::UNASSIGNED_SYSTEM_ADDRESS) return false;
        if (allow_compress && compression_ && algo_) {
            // thread_local 复用：swapped 后 compressed 拿到旧 message 缓冲，下次 clear 重用。
            thread_local std::vector<uint8_t> compressed;
            compressed.clear();
            if (!algo_->CompressInto(message, compressed)) {
                LOG(LOG_WARN, "[TanHost] 目标[", label_, "] 压缩失败，bytes=", message.size());
                return false;
            }
            message.swap(compressed);
        }
        if (allow_encrypt && secure_) {
            uint8_t sign[8];
            if (!ComputeGcmSign(message, session_key_, send_num_, sign)) {
                LOG(LOG_ERROR, "[TanHost] 目标[", label_, "] GCM 签名失败");
                return false;
            }
            ++send_num_;
            message.insert(message.end(), sign, sign + 8);
            if (!send_cipher_ || !send_cipher_->encrypt(message)) {
                LOG(LOG_ERROR, "[TanHost] 目标[", label_, "] AES-GCM 加密失败");
                return false;
            }
        }
        // thread_local：0xFE 前缀 + 消息的拼装缓冲复用，省掉每条上行一次分配。
        thread_local std::vector<uint8_t> wire;
        wire.clear();
        wire.reserve(message.size() + 1);
        wire.push_back(0xFE);
        wire.insert(wire.end(), message.begin(), message.end());
        const uint32_t receipt = peer_->Send(
            reinterpret_cast<const char*>(wire.data()), (int)wire.size(),
            MEDIUM_PRIORITY, RELIABLE_ORDERED, 0, server_, false);
        return receipt != 0;
    }

    // 目标地址：Restart 会在停线程后改写，因此不能是 const。
    std::string host_;
    int port_;
    // 登录身份：预连接路径先空着，客人 Login 解析出来后由 SetLoginInfo 补上。
    std::string player_name_;   // 仅 login_mu_ 下读写
    std::string skin_data_;     // 仅 login_mu_ 下读写
    std::mutex login_mu_;
    bool have_credentials_ = false;              // 仅 login_mu_ 下访问
    std::atomic<bool> login_started_{ false };   // Login 已发送（或正在生成链）
    const std::string label_;   // 客人 NetherNetID，仅用于日志区分多会话
    const uint32_t protocol_;   // 客人实际协议号（目标登录与包布局必须与它一致）
    PacketSink sink_;
    std::atomic<bool> running_{ false };
    std::atomic<bool> lost_{ false };
    std::atomic<bool> launched_{ false };   // Start 幂等
    std::atomic<bool> ready_{ false };      // 目标已下发 StartGame
    std::thread thread_;
    std::mutex queue_mutex_;
    std::condition_variable queue_cv_;   // SendToServer 入队即唤醒目标线程
    std::deque<std::vector<uint8_t>> queue_;
    size_t dropped_ = 0;   // 仅在 queue_mutex_ 下访问

    // 以下成员只在目标线程内访问。
    SLNet::RakPeerInterface* peer_ = nullptr;
    SLNet::SystemAddress server_ = SLNet::UNASSIGNED_SYSTEM_ADDRESS;
    std::unique_ptr<LoginSession> login_;
    std::unique_ptr<ZlibCompress> algo_;
    bool compression_ = false;
    bool network_ready_ = false;                  // 已收到目标 NetworkSettings（可发 Login）
    Clock::time_point login_deadline_{};          // 发出 Login 后开始计时
    bool secure_ = false;
    std::vector<uint8_t> session_key_;
    std::vector<uint8_t> forward_;   // 下行包合批缓冲（仅目标线程访问）
    // 下行发送线程与有界队列：压缩/dc->send 不得阻塞 RakNet 收包线程。
    std::thread up_thread_;
    std::thread down_thread_;
    std::mutex send_message_mutex_;   // 串行化目标方向的压缩/加密/发送
    std::mutex down_mutex_;
    std::condition_variable down_cv_;
    std::deque<std::vector<uint8_t>> down_queue_;
    size_t down_bytes_ = 0;          // 仅 down_mutex_ 下访问
    bool down_running_ = false;      // 仅 down_mutex_ 下访问
    static constexpr size_t kMaxDownQueueBytes = 16 * 1024 * 1024;
    // 假世界过渡闸门（目标 -> 客人方向）：StartGame 之后的数据先攒在这里，到期放行。
    std::atomic<int64_t> gate_deadline_ms_{ 0 };   // steady_clock 毫秒；0 = 不拦截，INT64_MAX = 手动挂起
    std::atomic<int64_t> post_start_delay_ms_{ 0 }; // StartGame 后的延迟（由客人会话设置）
    std::atomic<bool> post_start_hold_{ false };    // 手动模式：StartGame 后挂起
    std::atomic<bool> force_open_{ false };         // 手动放行已触发（StartGame 时不再挂起）
    std::atomic<bool> world_entered_{ false };      // 玩家已进入世界（113）
    std::atomic<int64_t> hold_since_ms_{ 0 };       // StartGame 后开始等世界确认的时刻
    std::deque<std::vector<uint8_t>> gated_;       // 仅目标线程访问
    size_t gated_bytes_ = 0;                       // 仅目标线程访问
    static constexpr size_t kMaxGateBytes = 32 * 1024 * 1024;
    std::unique_ptr<AesGcm> send_cipher_;
    std::unique_ptr<AesGcm> recv_cipher_;
    uint64_t send_num_ = 0;
    uint64_t recv_num_ = 0;
    std::atomic<uint64_t> up_msgs_{ 0 };
    std::atomic<uint64_t> down_msgs_{ 0 };
    std::atomic<uint64_t> up_fail_{ 0 };
    std::atomic<uint64_t> down_fail_{ 0 };
    int down_trace_ = 0;   // 前 30 个玩法包的诊断日志计数
};

BridgeTargetSession::BridgeTargetSession(std::string host, int port, std::string player_name,
                                         std::string skin_data, std::string label,
                                         uint32_t protocol_version, PacketSink sink)
    : impl_(std::make_unique<Impl>(std::move(host), port, std::move(player_name),
                                   std::move(skin_data), std::move(label),
                                   protocol_version, std::move(sink))) {}

BridgeTargetSession::~BridgeTargetSession() = default;

void BridgeTargetSession::Start() { impl_->Start(); }
void BridgeTargetSession::Stop() { impl_->Stop(); }
void BridgeTargetSession::RequestStop() { impl_->RequestStop(); }
void BridgeTargetSession::SetLoginInfo(std::string player_name, std::string skin_data) {
    impl_->SetLoginInfo(std::move(player_name), std::move(skin_data));
}
void BridgeTargetSession::SetPostStartDelay(int64_t delay_ms) {
    impl_->SetPostStartDelay(delay_ms);
}
void BridgeTargetSession::SetPostStartHold(bool hold) { impl_->SetPostStartHold(hold); }
void BridgeTargetSession::OpenForwardGate() { impl_->OpenForwardGate(); }
void BridgeTargetSession::NotifyPlayerEnteredWorld() { impl_->NotifyPlayerEnteredWorld(); }
bool BridgeTargetSession::Restart(const std::string& host, int port) {
    return impl_->Restart(host, port);
}
void BridgeTargetSession::SendToServer(const std::vector<uint8_t>& message) {
    impl_->SendToServer(message);
}
void BridgeTargetSession::SendToServer(std::vector<uint8_t>&& message) {
    impl_->SendToServer(std::move(message));
}
bool BridgeTargetSession::Ready() const { return impl_->Ready(); }
bool BridgeTargetSession::Lost() const { return impl_->Lost(); }
uint32_t BridgeTargetSession::ProtocolVersion() const { return impl_->ProtocolVersion(); }

// 桥接目标连通性自检：临时建一条 RakNet 连接，只走 RakNet 握手、不发任何 MC 包。
// 仅用于日志诊断（Geyser/BDS 是否可达、握手耗时）；失败不阻止建房 ——
// 客人进房时还会为每个会话重连目标，目标晚开机也能恢复。
bool TestBridgeTarget(const std::string& host, int port, int timeout_ms, std::string* detail) {
    SLNet::RakPeerInterface* peer = new SLNet::RakPeer();
    SLNet::SocketDescriptor sd;
    if (peer->Startup(1, &sd, 1) != SLNet::RAKNET_STARTED) {
        if (detail) *detail = "RakNet Startup 失败";
        delete peer;
        return false;
    }
    peer->SetMaximumIncomingConnections(0);
    const auto started_at = Clock::now();
    const SLNet::ConnectionAttemptResult cr =
        peer->Connect(host.c_str(), (unsigned short)port, nullptr, 0);
    if (cr != SLNet::CONNECTION_ATTEMPT_STARTED) {
        if (detail) *detail = "Connect 失败 result=" + std::to_string((int)cr);
        peer->Shutdown(100);
        delete peer;
        return false;
    }

    bool ok = false;
    bool failed = false;
    const auto deadline = started_at + std::chrono::milliseconds(timeout_ms);
    while (Clock::now() < deadline) {
        bool got_packet = false;
        for (SLNet::Packet* p = peer->Receive(); p; p = peer->Receive()) {
            got_packet = true;
            if (p->length == 0) {
                peer->DeallocatePacket(p);
                continue;
            }
            switch (p->data[0]) {
            case ID_CONNECTION_REQUEST_ACCEPTED: ok = true; break;
            case ID_CONNECTION_ATTEMPT_FAILED:
            case ID_DISCONNECTION_NOTIFICATION:
            case ID_CONNECTION_LOST: failed = true; break;
            default: break;
            }
            peer->DeallocatePacket(p);
        }
        if (ok || failed) break;
        if (!got_packet) RakSleep(1);
    }

    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        Clock::now() - started_at).count();
    if (ok) {
        if (detail) *detail = "耗时 " + std::to_string((long long)ms) + "ms";
    }
    else if (failed) {
        if (detail) *detail = "目标拒绝/断开（耗时 " + std::to_string((long long)ms) + "ms）";
    }
    else {
        if (detail) *detail = "超时 " + std::to_string(timeout_ms) + "ms（目标未响应）";
    }
    peer->Shutdown(100);
    delete peer;
    return ok;
}



// 桥接诊断日志：只记录包 ID/长度，不改动任何包体。
void AppendBridgeLog(const std::string& line) {
    static std::mutex m;
    std::lock_guard<std::mutex> lk(m);
    FILE* f = std::fopen("tan_host.bridge.log", "a");
    if (!f) return;
    std::fprintf(f, "%s\n", line.c_str());
    std::fclose(f);
}

} // namespace tanhost
