// TanGame.cpp
#include "TanGame.h"
#include "Logger.h"
#include "StartupParams.h"       // Params::RequestExit：工作线程不直接退进程（见 StartupParams.h）
#include "Base64Cpp.h"
#include "WebSocketVirtualWrapper.h"
#include "Network/TanLobby.h"     // TanLobbyWriteStatus：失败现场落盘（tan_lobby.status）
#include "Network/TanHostUtil.h"  // tanhost::ToUrlSafe
#include "engine_wrapper.h"
#include "TimeoutWatchService.h"

#include <openssl/evp.h>
#include <openssl/rand.h>
#include <json/json.h>
#include <rtc/rtc.hpp>

#include <algorithm>
#include <regex>
#include <cstring>
#include <cstdio>
#include <cctype>
#include <chrono>
#include <random>
#include <thread>
#include <sstream>
#include <variant>

namespace {

    // Base64 → URL-safe：实现收敜在 Network/TanHostUtil.h 的 tanhost::ToUrlSafe。
    // 之前本文件与 TanHostConfig.cpp 各写了一份，两处都是签名/房间凭证的同一步。
    std::string to_url_safe(std::string b64) { return tanhost::ToUrlSafe(std::move(b64)); }

    // URL 百分串转码：实现已收敛到 Network/TanHostUtil.h 的 tanhost::UrlEncode
    // （与本文件原有副本逐 token 等价，84 token）。
    using tanhost::UrlEncode;
    using tanhost::ParseJson;

    void random_bytes(uint8_t* out, size_t n) {
        if (RAND_bytes(out, static_cast<int>(n)) == 1) return;
        static thread_local std::mt19937_64 rng(
            std::random_device{}() ^
            static_cast<uint64_t>(std::chrono::high_resolution_clock::now().time_since_epoch().count()) ^
            static_cast<uint64_t>(std::hash<std::thread::id>{}(std::this_thread::get_id()))
        );
        for (size_t i = 0; i < n; ++i) out[i] = static_cast<uint8_t>(rng() & 0xFF);
    }

    // 随机 RFC-4122 v4 GUID，用作 Type=1 信令的逐消息 MessageId。
    std::string random_guid() {
        uint8_t b[16];
        random_bytes(b, 16);
        b[6] = static_cast<uint8_t>((b[6] & 0x0F) | 0x40);   // version 4
        b[8] = static_cast<uint8_t>((b[8] & 0x3F) | 0x80);   // variant 10xx
        char buf[37];
        std::snprintf(buf, sizeof(buf),
            "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
            b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7],
            b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
        return std::string(buf);
    }

    bool aes_ecb_128_encrypt_block(const uint8_t key[16],
        const uint8_t plaintext[16],
        uint8_t ciphertext[16]) {
        EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
        if (!ctx) return false;
        bool ok = false;
        do {
            if (1 != EVP_EncryptInit_ex(ctx, EVP_aes_128_ecb(), nullptr, key, nullptr)) break;
            EVP_CIPHER_CTX_set_padding(ctx, 0);
            int outlen1 = 0, outlen2 = 0;
            if (1 != EVP_EncryptUpdate(ctx, ciphertext, &outlen1, plaintext, 16)) break;
            if (1 != EVP_EncryptFinal_ex(ctx, ciphertext + outlen1, &outlen2)) break;
            if (outlen1 + outlen2 != 16) break;
            ok = true;
        } while (false);
        EVP_CIPHER_CTX_free(ctx);
        return ok;
    }

    // JSON 解析：同样收敛到 tanhost::ParseJson。
    bool parse_json(const std::string& t, Json::Value& out) { return ParseJson(t, out); }

    const char* pc_state_name(rtc::PeerConnection::State s) {
        switch (s) {
        case rtc::PeerConnection::State::New:          return "New";
        case rtc::PeerConnection::State::Connecting:   return "Connecting";
        case rtc::PeerConnection::State::Connected:    return "Connected";
        case rtc::PeerConnection::State::Disconnected: return "Disconnected";
        case rtc::PeerConnection::State::Failed:       return "Failed";
        case rtc::PeerConnection::State::Closed:       return "Closed";
        }
        return "?";
    }

} // namespace


TanLobbyGameCtx::TanLobbyGameCtx(bool disout) : m_disout(disout) {
    LOG(LOG_SCRIPTING, "[TanLobbyGameCtx] Created (disout=", disout, ")");
}

TanLobbyGameCtx::~TanLobbyGameCtx() {
    LOG(LOG_SCRIPTING, "[TanLobbyGameCtx] destructor called");
    shutdown();
    // 不再 join keepalive 线程：它由 weak_ptr 自退出，见 stopKeepalive()。
    // 在析构函数里 join 会让「持 GIL 的调用方等 keepalive 线程」与
    // 「keepalive 线程的 doExit → PyGILState_Ensure 等 GIL」互相等待。
    LOG(LOG_SCRIPTING, "[TanLobbyGameCtx] Destroyed");
}

int64_t TanLobbyGameCtx::GetRandomData() {
    uint8_t buf[8];
    random_bytes(buf, 8);
    int64_t num = 0;
    std::memcpy(&num, buf, 8);
    int64_t result = num % 9223372036854775806LL;
    return result < 0 ? -result : result;
}
void TanLobbyGameCtx::setOnDataChannelMessage(OnDataChannelMessage cb) {
    std::lock_guard<std::mutex> lk(m_callback_mutex);
    m_on_dc_message = std::move(cb);
}

void TanLobbyGameCtx::setOnDataChannelOpen(OnDataChannelOpen cb) {
    std::lock_guard<std::mutex> lk(m_callback_mutex);
    m_on_dc_open = std::move(cb);
    if (m_dc_open && m_on_dc_open) {
        auto local_cb = m_on_dc_open;
        try { local_cb(); }
        catch (const std::exception& e) {
            LOG(LOG_SCRIPTING, "[TanLobbyGameCtx] onOpen callback threw: ", e.what());
        }
    }
}

void TanLobbyGameCtx::setOnDataChannelClose(OnDataChannelClose cb) {
    std::lock_guard<std::mutex> lk(m_callback_mutex);
    m_on_dc_close = std::move(cb);
}
bool TanLobbyGameCtx::sendDataChannelMessage(const std::vector<uint8_t>& data) {
    if (!m_dc_open) {
        LOG(LOG_SCRIPTING, "[TanLobbyGameCtx] sendDataChannelMessage: reliable DC not open, drop ", data.size(), " bytes");
        return false;
    }
    // 锁内取快照：直接读 m_dc_reliable 会与 shutdown() 的 reset() 竞争（见
    // TanGame.h 的 dcReliableSnapshot 说明）。
    auto dc = dcReliableSnapshot();
    if (!dc) return false;
    if (data.empty()) return true;

    // 按 NetherNet 的方式分段：每帧以 1 字节「剩余段数」计数器开头，从
    // totalSegments-1 递减，最后一帧为 0。maxMessageSize() 是对端声明的**整条消息**
    // 上限（RFC 8841），所以一帧连计数器在内不能超过它。
    size_t segment_payload = DEFAULT_MAX_MESSAGE_SIZE;
    {
        const size_t peer_max = dc->maxMessageSize();
        if (peer_max > 1) segment_payload = peer_max - 1;
    }

    const size_t total = (data.size() - 1) / segment_payload + 1;
    if (total > MAX_SEGMENTS) {
        LOG(LOG_ERROR, "[TanLobbyGameCtx] message too large: ", data.size(),
            " bytes needs ", total, " segments, the counter is a single byte");
        return false;
    }

    // 帧缓冲跨段复用：稳态零分配（dc->send 内部会把内容拷进 binary，
    // 因此复用本缓冲是安全的）。
    std::vector<uint8_t> frame;
    frame.reserve(1 + segment_payload);

    try {
        int remaining = static_cast<int>(total) - 1;
        for (size_t offset = 0; offset < data.size(); offset += segment_payload) {
            const size_t len = (std::min)(segment_payload, data.size() - offset);
            frame.clear();
            frame.push_back(static_cast<uint8_t>(remaining));
            frame.insert(frame.end(), data.begin() + offset, data.begin() + offset + len);
            dc->send(reinterpret_cast<const std::byte*>(frame.data()), frame.size());
            --remaining;
        }
        return true;
    }
    catch (const std::exception& e) {
        LOG(LOG_SCRIPTING, "[TanLobbyGameCtx] dc->send threw: ", e.what());
        return false;
    }
}

// unified exit: trigger Python event + optional process exit
void TanLobbyGameCtx::doExit(const char* event_name, int exit_code) {
    LOG(LOG_ERROR, "[TanLobbyGameCtx] doExit: event=", event_name, " code=", exit_code);
    // 失败现场：把「哪个阶段失败了 + 事件名/退出码」写进 tan_lobby.status，
    // 启动器在进程退出后会读这个文件弹窗（控制台内容关掉就看不到了）。
    TanLobbyWriteStatus("exit", std::string(event_name ? event_name : "?")
        + " code=" + std::to_string(exit_code));
    PythonEventEngine e;
    e.trigger(event_name, exit_code);
    if (m_disout) {
        LOG(LOG_ERROR, "[TanLobbyGameCtx] disout enabled, exiting with code ", exit_code);
        // 本函数可能跑在 keepalive/回调线程上：直接 exit() 会让其它线程在
        // atexit 链/静态析构里与解释器竞争。只请求退出，由主线程安全点落地。
        Params::RequestExit(exit_code);
    }
}

void TanLobbyGameCtx::shutdown() {
    LOG(LOG_SCRIPTING, "[TanLobbyGameCtx] shutdown() called");
    // 顺序有意为之：先置 m_closing / m_keepalive_running，再停 keepalive 与
    // 释放 ws/dc/pc。keepalive 线程据此能安静退出（它本身不再触发任何事件，
    // 掉线上报统一由 WebSocketClientImpl 的 onConnection(false) 负责）。
    m_closing.store(true, std::memory_order_release);
    m_running.store(false, std::memory_order_release);   // 各看门狗线程据此退出
    stopKeepalive();
    m_dc_open = false;
    // 丢掉可能残留的半条消息：否则重连后第一帧会被拼到上一会话的尾巴上。
    {
        std::lock_guard<std::mutex> lk(m_recv_mutex);
        m_recv_buf.clear();
        m_recv_expected = -1;
    }

    {
        std::lock_guard<std::mutex> lk(m_signaling_mutex);

        if (m_dc_reliable) {
            try { m_dc_reliable->close(); }
            catch (const std::exception& e) {
                LOG(LOG_SCRIPTING, "[TanLobbyGameCtx] dc_reliable->close threw: ", e.what());
            }
            catch (...) {
                LOG(LOG_SCRIPTING, "[TanLobbyGameCtx] dc_reliable->close threw unknown");
            }
            m_dc_reliable.reset();
        }
        if (m_dc_unreliable) {
            try { m_dc_unreliable->close(); }
            catch (const std::exception& e) {
                LOG(LOG_SCRIPTING, "[TanLobbyGameCtx] dc_unreliable->close threw: ", e.what());
            }
            catch (...) {
                LOG(LOG_SCRIPTING, "[TanLobbyGameCtx] dc_unreliable->close threw unknown");
            }
            m_dc_unreliable.reset();
        }
        if (m_pc) {
            try { m_pc->close(); }
            catch (const std::exception& e) {
                LOG(LOG_SCRIPTING, "[TanLobbyGameCtx] pc->close threw: ", e.what());
            }
            catch (...) {
                LOG(LOG_SCRIPTING, "[TanLobbyGameCtx] pc->close threw unknown");
            }
            m_pc.reset();
        }
    }

    // m_ws_client 用独立锁释放（见 TanGame.h 关于锁环的说明）。
    // 此前是「持 m_ws_mutex 读 vs 无锁 reset」，无锁一侧会读到正在被释放的对象。
    {
        std::lock_guard<std::mutex> lk(m_ws_mutex);
        m_ws_client.reset();
    }
}

bool TanLobbyGameCtx::sendControlMessage(int type) {
    Json::Value root;
    root["Type"] = type;
    Json::StreamWriterBuilder b;
    b["indentation"] = "";
    // Json::writeString 理论上可抛（writer 配置异常）；这条路径由 keepalive
    // 线程调用，异常穿透到线程函数会 std::terminate。
    std::string payload;
    try {
        payload = Json::writeString(b, root);
    }
    catch (const std::exception& e) {
        LOG(LOG_ERROR, "[TanLobbyGameCtx] sendControlMessage serialize failed: ", e.what());
        return false;
    }
    catch (...) {
        LOG(LOG_ERROR, "[TanLobbyGameCtx] sendControlMessage serialize failed (unknown)");
        return false;
    }

    // 锁内只取快照，网络写放在锁外：sendData 走的是真实 socket，
    // 持锁做 I/O 会让 shutdown()（持 GIL 的线程）被网络延迟拖住。
    std::shared_ptr<WebSocketClient> ws;
    {
        std::lock_guard<std::mutex> lk(m_ws_mutex);
        ws = m_ws_client;
    }
    if (!ws || !ws->isConnected()) return false;
    ws->sendData(payload);
    return true;
}

bool TanLobbyGameCtx::sendSignalingMessage(const std::string& message_payload) {
    Json::Value root;
    root["Type"] = 1;

    // m_nethernet_id_to 是服务端下发的 NetherNet ID（十进制字符串）。
    // 不能直接 std::stoull：空串/非数字/超出 uint64 都会抛异常，而本函数由 libdatachannel
    // 的 C 回调调用，异常穿透会直接 std::terminate。
    uint64_t to_num = 0;
    try {
        to_num = std::stoull(m_nethernet_id_to);
    }
    catch (const std::exception& e) {
        LOG(LOG_ERROR, "[TanLobbyGameCtx] invalid nethernet_id_to='",
            m_nethernet_id_to, "': ", e.what());
        return false;
    }
    catch (...) {
        LOG(LOG_ERROR, "[TanLobbyGameCtx] invalid nethernet_id_to='", m_nethernet_id_to, "'");
        return false;
    }
    root["To"] = static_cast<Json::UInt64>(to_num);

    root["From"] = m_nethernet_id_from;
    root["Message"] = message_payload;
    // 逐消息 GUID。参考客户端（CDS Launcher SignalingClient.cs，CDSProxy 的
    // NeteaseSignalingClient.sendType1 与之镜像）每条 Type=1 都带。
    // ⚠ 保留 "From"：本项目「缺字节必炸、多字节不炸」的既有口径下，已实测连通的
    //   字段不回退删除（更新版删掉了 From，但无现场证据支持）。
    root["MessageId"] = random_guid();

    Json::StreamWriterBuilder b;
    b["indentation"] = "";
    std::string payload;
    try {
        payload = Json::writeString(b, root);
    }
    catch (const std::exception& e) {
        LOG(LOG_ERROR, "[TanLobbyGameCtx] sendSignalingMessage serialize failed: ", e.what());
        return false;
    }
    catch (...) {
        LOG(LOG_ERROR, "[TanLobbyGameCtx] sendSignalingMessage serialize failed (unknown)");
        return false;
    }

    std::shared_ptr<WebSocketClient> ws;
    {
        std::lock_guard<std::mutex> lk(m_ws_mutex);
        ws = m_ws_client;
    }
    if (!ws || !ws->isConnected()) return false;
    ws->sendData(payload);
    return true;
}

void TanLobbyGameCtx::startKeepalive() {
    if (m_keepalive_running.exchange(true)) return;
    std::weak_ptr<TanLobbyGameCtx> weak_self = shared_from_this();
    m_keepalive_thread = std::thread([weak_self]() {
        using namespace std::chrono;

        // 退出原因决定是否上报「无效 token」：Stopped = 主动停止（shutdown/析构），
        // WsClosed = WebSocket 真掉线。不能无条件上报，否则游戏内主动断开也会被报成
        // token 失效，甚至用错误码终止正常关闭的进程。
        enum class KeepaliveExit { Stopped, WsClosed };
        KeepaliveExit reason = KeepaliveExit::Stopped;

        int64_t next_ping_at_sec = 0;
        LOG(LOG_SCRIPTING, "[TanLobbyGameCtx] keepalive thread started");
        while (true) {
            auto self = weak_self.lock();
            if (!self) { reason = KeepaliveExit::Stopped; break; }   // 对象已析构
            if (!self->m_keepalive_running.load(std::memory_order_acquire)) {
                reason = KeepaliveExit::Stopped; break;
            }
            if (self->m_closing.load(std::memory_order_acquire)) {
                reason = KeepaliveExit::Stopped; break;              // shutdown() 主动关闭
            }
            // 通过快照读 m_ws_client：shutdown() 可能在另一线程 reset() 它。
            {
                auto ws = self->wsClientSnapshot();
                if (!ws || !ws->isConnected()) {
                    reason = KeepaliveExit::WsClosed; break;
                }
            }
            int64_t now_sec = duration_cast<seconds>(system_clock::now().time_since_epoch()).count();
            if (now_sec >= next_ping_at_sec) {
                self->sendControlMessage(0);
                next_ping_at_sec = now_sec + KEEPALIVE_HEARTBEAT_SEC;
            }
            // ⚠ 不再补发 Type=2：TURN 凭据在 onConnection() 申请一次，之后由
            //   scheduleTurnCredentialRefresh 按 ExpirationInSeconds 定时刷新（旧实现每 2s 补
            //   一次属忙轮询）。改用条件变量节拍等待：stopKeepalive()/shutdown() notify 即醒，
            //   关停尾部延迟从最长 2s 降到微秒级，正常路径仍按 2s 醒来检查。
            // ⚠ 等待期间不再 self.reset()：CV/锁是成员，wait 必须持引用；代价只是析构最多
            //   推迟到本轮等待结束，而 shutdown() 不 join 本线程，无死锁风险。
            {
                std::unique_lock<std::mutex> lk(self->m_keepalive_cv_mutex);
                self->m_keepalive_cv.wait_for(lk, seconds(2), [&self] {
                    return !self->m_keepalive_running.load(std::memory_order_acquire)
                        || self->m_closing.load(std::memory_order_acquire);
                });
            }
        }
        LOG(LOG_SCRIPTING, "[TanLobbyGameCtx] keepalive thread exited, reason=",
            (reason == KeepaliveExit::WsClosed ? "ws_closed" : "stopped"));

        // ⚠ 这里**不上报**任何事件：WebSocket 自己掉线时 WebSocketClientImpl 已经
        //   通过 onConnection(false) 触发过 "on_nethernet_ws_closed"，本线程再补一条
        //   "on_nethernet_invalid_token"（退出码 5）就是同一故障报两次，而且会把
        //   一次普通断线误报成 token 失效。reason 仅用于日志区分退出原因。
        });
}

void TanLobbyGameCtx::stopKeepalive() {
    m_keepalive_running.store(false, std::memory_order_release);
    // 唤醒正在 CV 节拍等待里的 keepalive 线程，使其立刻退出（不再等满 2s）。
    m_keepalive_cv.notify_all();
    // 关键：**不 join**。stopKeepalive() 由 shutdown() 调用，而 shutdown() 的触发方
    //（~TanLobbyGameCtx / ~NetherNetConnectInstance）持有 GIL，keepalive 线程退出前会走
    // doExit -> trigger -> PyGILState_Ensure()，join 即 ABBA 死锁。
    // 改为 detach + weak_ptr 自退出：线程被 CV 唤醒后立刻跳出。
    if (m_keepalive_thread.joinable()) {
        m_keepalive_thread.detach();
    }
}

void TanLobbyGameCtx::requestTurnConfig() {
    LOG(LOG_SCRIPTING, "[TanLobbyGameCtx] request TURN config (Type=2)");
    sendControlMessage(2);
}

// TURN 凭据会过期。服务端下发 ExpirationInSeconds，据此在到期前提前一点再要一份
// （预留 300s，最少 60s），**绝不轮询**。新的排期通过 m_turn_refresh_gen 让旧等待者失效。
// ⚠ 走全局 TimeoutWatchService 的一次性排期，而不是每条凭据起一条 detached 线程
//   （与 TanGame 的 4 个阶段看门狗同一口径：线程数不与看门狗数挂钩）。
void TanLobbyGameCtx::scheduleTurnCredentialRefresh(int expiration_sec) {
    int refresh_after = expiration_sec - 300;
    if (refresh_after < 60) refresh_after = 60;

    const uint64_t gen = ++m_turn_refresh_gen;
    LOG(LOG_SCRIPTING, "[TanLobbyGameCtx] schedule TURN credential refresh in ", refresh_after, "s");

    // add() 的 intervalMs 是 int：极端长的有效期夹到 int 上限（约 24.8 天），
    // 超出部分本来也不可能在单次会话里等到。
    const int64_t interval_ms = static_cast<int64_t>(refresh_after) * 1000;
    const int watch_interval = interval_ms > 2147483647LL ? 2147483647 : static_cast<int>(interval_ms);

    std::weak_ptr<TanLobbyGameCtx> weak_self = shared_from_this();
    TimeoutWatchService::instance().add(watch_interval,
        [weak_self, gen]() -> bool {
            auto self = weak_self.lock();
            if (!self) return true;                                             // 已析构
            if (self->m_turn_refresh_gen.load(std::memory_order_acquire) != gen) return true;  // 已被更新的排期取代
            if (self->m_closing.load(std::memory_order_acquire)) return true;
            if (!self->m_running.load(std::memory_order_acquire)) return true;
            // ⚠ 这一步目前拿到的凭据**无处可用**：PeerConnection 没有 setConfiguration()，
            //   已建好的 PC 换不了 ICE 服务器；而 handleType2 的第二条 Type=2 会被
            //   "PC 已建"闸门挡掉（见 handleType2_TurnConfig 的注释）。保留它的理由：
            //   libdatachannel 一旦补上 setConfiguration，这里就是唯一的接线点；
            //   而且它只是每次凭据周期发一个 WebSocket 控制帧，成本可忽略。
            LOG(LOG_SCRIPTING, "[TanLobbyGameCtx] TURN credentials near expiry, re-requesting "
                               "(credentials are cached for a future PC; current PC keeps its ICE set)");
            self->requestTurnConfig();
            return true;                                                        // 一次性排期
        });
}

void TanLobbyGameCtx::onConnection(bool connected) {
    LOG(LOG_SCRIPTING, "[TanLobbyGameCtx] onConnection connected=", connected);
    if (connected) {
        m_ws_connected.store(true, std::memory_order_release);
        TanLobbyWriteStatus("nethernet-ws-open", "");
        startKeepalive();
        startTurnConfigTimeout();
        // 连上就立刻要一次 TURN 载荷，而不是等下一次心跳。后续的重新申请由
        // ExpirationInSeconds 驱动（见 scheduleTurnCredentialRefresh）。
        requestTurnConfig();
    }
    else {
        TanLobbyWriteStatus("nethernet-ws-closed", "");
        doExit("on_nethernet_ws_closed", EXIT_CODE_WS_CONNECT);
    }
}

void TanLobbyGameCtx::onDataReceived(const std::string& content, size_t size) {
    m_received_any.store(true, std::memory_order_release);
    LOG(LOG_SCRIPTING, "[TanLobbyGameCtx] onDataReceived size=", size, " content=", content);
    handleIncomingMessage(content);
}

void TanLobbyGameCtx::handleIncomingMessage(const std::string& json_str) {
    Json::Value root;
    if (!parse_json(json_str, root)) {
        LOG(LOG_SCRIPTING, "[TanLobbyGameCtx] failed to parse incoming JSON");
        return;
    }
    int type = root.get("Type", -1).asInt();
    std::string from = root.get("From", "").asString();
    std::string message = root.get("Message", "").asString();
    // 信令服下发的 TURN 凭据以 From="signalingServer" 标记；参考实现按 From 判定，
    // 不依赖 Type（部分服务端的该消息没有 Type 字段）。先处理它，避免被当成未知类型丢掉。
    if (from == "signalingServer") {
        handleType2_TurnConfig(message);
        return;
    }
    switch (type) {
    case 2: handleType2_TurnConfig(message); break;
    case 1: handleType1_Signaling(from, message); break;
    default:
        LOG(LOG_SCRIPTING, "[TanLobbyGameCtx] unknown Type=", type);
        break;
    }
}

void TanLobbyGameCtx::handleType2_TurnConfig(const std::string& turn_config_json) {
    if (m_turn_received.load(std::memory_order_acquire)) {
        // 【逻辑变更】原为 exchange(true) 的"先占闸门再校验"。本条 Type=2 落在这里
        // 只有一个来源：setupPeerConnection 里的凭据刷新排期到点后重新申请的配置。
        // libdatachannel 的 PeerConnection 没有 setConfiguration()（见
        // application/include/libdatachannel/rtc/peerconnection.hpp），新凭据无法应用到
        // 已建好的 PC 上 —— 所以忽略是对的，但必须说清这是**既定设计**而不是漏了复位点：
        // m_turn_received 全仓故意没有 store(false)，它同时是"Type=2 已到"的看门狗
        // done 条件与"PC 只建一次"的闸门，复位它会让 startTurnConfigTimeout 的看门狗
        // 立刻再建一个 PC。
        LOG(LOG_SCRIPTING, "[TanLobbyGameCtx] Type=2 received again, ignored "
                           "(PC already built; refreshed credentials cannot be applied)");
        return;
    }
    // ⚠ 先校验再占闸门。原实现一进来就 exchange(true)，若这条 TURN 配置解析失败，
    //   setupPeerConnection 内部 return，而闸门已经落下 —— 于是：
    //   ① Type=2 侧不会再试；② startTurnConfigTimeout 的 done() 已经为真，看门狗被注销，
    //   不会再用空 ICE 列表兜底；③ startWebRtcTimeout 只在 setupPeerConnection 里启动，
    //   也不会兜底。结果是一条**永不建 PC、也不报错退出**的僵尸连接，只能等上层超时。
    //   把闸门挪到校验之后，坏配置就会退化成"看门狗到点、带空 ICE 建 PC"的既定降级路径。
    Json::Value probe;
    if (!parse_json(turn_config_json, probe)) {
        LOG(LOG_ERROR, "[TanLobbyGameCtx] TURN config is not valid JSON, "
                       "falling back to the no-ICE timeout path");
        return;                                  // 不占闸门 ⇒ 看门狗仍会兜底
    }
    if (m_turn_received.exchange(true)) {         // 与看门狗回调争用同一闸门
        LOG(LOG_SCRIPTING, "[TanLobbyGameCtx] Type=2 lost the race with the timeout path, ignored");
        return;
    }
    LOG(LOG_SCRIPTING, "[TanLobbyGameCtx] Type=2 TURN config received, setting up PeerConnection");
    setupPeerConnection(turn_config_json);
}

void TanLobbyGameCtx::setupPeerConnection(const std::string& turn_config_json) {
    Json::Value turn;
    if (!parse_json(turn_config_json, turn)) {
        LOG(LOG_SCRIPTING, "[TanLobbyGameCtx] failed to parse TURN config");
        return;
    }

    rtc::Configuration config;
    if (turn.isMember("TurnAuthServers") && turn["TurnAuthServers"].isArray()) {
        for (const auto& srv : turn["TurnAuthServers"]) {
            std::string user = srv.get("Username", "").asString();
            std::string pass = srv.get("Password", "").asString();
            std::string user_enc = UrlEncode(user);
            std::string pass_enc = UrlEncode(pass);
            if (!srv.isMember("Urls") || !srv["Urls"].isArray()) continue;
            for (const auto& u : srv["Urls"]) {
                std::string url = u.asString();
                if (url.rfind("turn:", 0) == 0) {
                    std::string host_port = url.substr(5);
                    std::string full = "turn:" + user_enc + ":" + pass_enc + "@" + host_port;
                    LOG(LOG_SCRIPTING, "[TanLobbyGameCtx] add ICE server: turn:***@", host_port);
                    config.iceServers.emplace_back(full);
                }
                else {
                    LOG(LOG_SCRIPTING, "[TanLobbyGameCtx] add ICE server: ", url);
                    config.iceServers.emplace_back(url);
                }
            }
        }
    }

    // 凭据会过期；ExpirationInSeconds 告诉我们何时再要一份。为 0 时（「完全没有
    // TURN」的降级路径）没有可刷新的东西 —— 之后的 Type=2 也无法应用到已创建的
    // PeerConnection 上，所以直接关掉刷新。
    int expiration_sec = 0;
    if (turn.isMember("ExpirationInSeconds") &&
        (turn["ExpirationInSeconds"].isInt() || turn["ExpirationInSeconds"].isUInt())) {
        expiration_sec = turn["ExpirationInSeconds"].asInt();
    }
    if (expiration_sec > 0) {
        scheduleTurnCredentialRefresh(expiration_sec);
    }
    else {
        LOG(LOG_SCRIPTING, "[TanLobbyGameCtx] no ExpirationInSeconds, TURN credential refresh disabled");
    }

    m_connection_id = std::to_string(GetRandomData());
    LOG(LOG_SCRIPTING, "[TanLobbyGameCtx] connection_id=", m_connection_id);
    TanLobbyWriteStatus("nethernet-pc-setup", "connection_id=" + m_connection_id);

    // 锁只圈成员赋值，不圈 libdatachannel 调用 —— 与 handleType1_Signaling 同口径。
    // 持 m_signaling_mutex 调第三方库时存在三向死锁环：libdatachannel 的处理器线程
    // 持内部锁执行我们的回调（onStateChange 失败 → handleConnectionLost → doExit →
    // PythonEventEngine::trigger）要 GIL；本线程持 m_signaling_mutex 等它的内部锁；
    // Python 插件线程持 GIL 调 send_packet → dcReliableSnapshot() 等 m_signaling_mutex。
    auto pc = std::make_shared<rtc::PeerConnection>(config);

    std::weak_ptr<TanLobbyGameCtx> weak_self = shared_from_this();

    pc->onLocalDescription([weak_self](rtc::Description desc) {
        auto self = weak_self.lock();
        if (!self) return;

        std::string sdp = static_cast<std::string>(desc);

        static const std::regex o_line_re(R"(\no=(\S+) (\d+) \d+ )");
        sdp = std::regex_replace(sdp, o_line_re, "\no=$1 $2 2 ");

        std::string type = desc.typeString();

        std::string payload = "CONNECTREQUEST " + self->m_connection_id + " " + sdp;
        if (!self->sendSignalingMessage(payload)) {
            LOG(LOG_ERROR, "[TanLobbyGameCtx] failed to send CONNECTREQUEST (ws not ready)");
        }

        self->startConnectResponseTimeout();
        });

    pc->onLocalCandidate([weak_self](rtc::Candidate cand) {
        auto self = weak_self.lock();
        if (!self) return;
        std::string cand_str = static_cast<std::string>(cand);
        LOG(LOG_SCRIPTING, "[TanLobbyGameCtx] onLocalCandidate: ", cand_str);
        std::string payload = "CANDIDATEADD " + self->m_connection_id + " " + cand_str;
        if (!self->sendSignalingMessage(payload)) {
            LOG(LOG_ERROR, "[TanLobbyGameCtx] failed to send CANDIDATEADD (ws not ready)");
        }
        });

    pc->onStateChange([weak_self](rtc::PeerConnection::State state) {
        auto self = weak_self.lock();
        if (!self) return;
        LOG(LOG_SCRIPTING, "[TanLobbyGameCtx] PC state=", pc_state_name(state));

        if (state == rtc::PeerConnection::State::Connected) {
            self->m_pc_connected.store(true, std::memory_order_release);
            TanLobbyWriteStatus("nethernet-pc-connected", "");
        }
        else if (state == rtc::PeerConnection::State::Failed ||
            state == rtc::PeerConnection::State::Disconnected ||
            state == rtc::PeerConnection::State::Closed) {
            self->handleConnectionLost();
        }
        });

    pc->onGatheringStateChange([weak_self](rtc::PeerConnection::GatheringState s) {
        auto self = weak_self.lock();
        if (!self) return;
        LOG(LOG_SCRIPTING, "[TanLobbyGameCtx] PC gathering state=", static_cast<int>(s));
        });
    rtc::DataChannelInit unrel_init;
    unrel_init.reliability.unordered = true;
    unrel_init.reliability.maxRetransmits = 0;
    auto dc_unrel = pc->createDataChannel("UnreliableDataChannel", unrel_init);

    dc_unrel->onOpen([]() {
        LOG(LOG_SCRIPTING, "[TanLobbyGameCtx] UnreliableDataChannel opened (no business data)");
        });

    dc_unrel->onMessage([](rtc::message_variant msg) {
        LOG(LOG_WARN, "[TanLobbyGameCtx] Unexpected message on UnreliableDataChannel");
        });

    rtc::DataChannelInit rel_init;
    auto dc_rel = pc->createDataChannel("ReliableDataChannel", rel_init);

    dc_rel->onOpen([weak_self]() {
        auto self = weak_self.lock();
        if (!self) return;
        LOG(LOG_SCRIPTING, "[TanLobbyGameCtx] DataChannel MC opened");

        self->m_dc_open = true;
        TanLobbyWriteStatus("nethernet-ready", "datachannel open");
        OnDataChannelOpen cb;
        {
            std::lock_guard<std::mutex> lk(self->m_callback_mutex);
            cb = self->m_on_dc_open;
        }
        if (cb) {
            try { cb(); }
            catch (const std::exception& e) {
                LOG(LOG_SCRIPTING, "[TanLobbyGameCtx] onOpen user callback threw: ", e.what());
            }
        }
        });

    dc_rel->onClosed([weak_self]() {
        auto self = weak_self.lock();
        if (!self) return;
        LOG(LOG_SCRIPTING, "[TanLobbyGameCtx] DataChannel MC closed");

        self->m_dc_open = false;

        OnDataChannelClose cb;
        {
            std::lock_guard<std::mutex> lk(self->m_callback_mutex);
            cb = self->m_on_dc_close;
        }
        if (cb) {
            try { cb(); }
            catch (const std::exception& e) {
                LOG(LOG_SCRIPTING, "[TanLobbyGameCtx] onClose user callback threw: ", e.what());
            }
        }

        self->handleConnectionLost();
        });

    dc_rel->onError([weak_self](std::string err) {
        auto self = weak_self.lock();
        if (!self) return;
        LOG(LOG_SCRIPTING, "[TanLobbyGameCtx] DataChannel error: ", err);
        });

    dc_rel->onMessage([weak_self](rtc::message_variant msg) {
        auto self = weak_self.lock();
        if (!self) return;

        std::vector<uint8_t> frame;
        if (auto* bin = std::get_if<rtc::binary>(&msg)) {
            frame.reserve(bin->size());
            for (auto b : *bin) frame.push_back(static_cast<uint8_t>(b));
        }
        else if (auto* str = std::get_if<std::string>(&msg)) {
            frame.assign(str->begin(), str->end());
        }

        // NetherNet 成帧：[uint8 剩余段数][chunk]。两份参考实现都会丢弃短于 2 字节的帧。
        if (frame.size() < 2) {
            LOG(LOG_WARN, "[TanLobbyGameCtx] dropping short frame, size=", frame.size());
            return;
        }

        // 分片重组：只有计数器递减到 0 的那一帧才向上交付完整消息。
        std::vector<uint8_t> message;
        {
            std::lock_guard<std::mutex> lk(self->m_recv_mutex);
            const uint8_t remaining = frame[0];
            if (self->m_recv_expected >= 0 &&
                remaining != static_cast<uint8_t>(self->m_recv_expected)) {
                LOG(LOG_WARN, "[TanLobbyGameCtx] out-of-order segment: expected ",
                    self->m_recv_expected, ", got ", static_cast<int>(remaining),
                    " - dropping the whole message");
                self->m_recv_buf.clear();
                self->m_recv_expected = -1;
                return;
            }
            self->m_recv_buf.insert(self->m_recv_buf.end(), frame.begin() + 1, frame.end());
            if (remaining > 0) {
                self->m_recv_expected = static_cast<int>(remaining) - 1;
                return;
            }
            message.swap(self->m_recv_buf);
            self->m_recv_expected = -1;
        }

        OnDataChannelMessage cb;
        {
            std::lock_guard<std::mutex> lk(self->m_callback_mutex);
            cb = self->m_on_dc_message;
        }
        if (cb && !message.empty()) {
            try { cb(message); }
            catch (const std::exception& e) {
                LOG(LOG_SCRIPTING, "[TanLobbyGameCtx] onMessage user callback threw: ", e.what());
            }
        }
        });

    // 回调都挂完再一次性发布到成员：发布前的调用方（SendThread / signaling）
    // 看到 m_pc 为空会走各自的重试或丢弃分支，不会读到半初始化的对象。
    {
        std::lock_guard<std::mutex> lk(m_signaling_mutex);
        m_pc = pc;
        m_dc_unreliable = dc_unrel;
        m_dc_reliable = dc_rel;
    }
    startWebRtcTimeout();
}

void TanLobbyGameCtx::handleType1_Signaling(const std::string& from, const std::string& message) {
    if (from != m_nethernet_id_to) {
        LOG(LOG_SCRIPTING, "[TanLobbyGameCtx] Type=1 from unexpected sender: ", from);
        return;
    }

    auto firstSpace = message.find(' ');
    if (firstSpace == std::string::npos) return;
    auto secondSpace = message.find(' ', firstSpace + 1);
    if (secondSpace == std::string::npos) return;

    std::string cmd = message.substr(0, firstSpace);
    std::string connId = message.substr(firstSpace + 1, secondSpace - firstSpace - 1);
    std::string content = message.substr(secondSpace + 1);

    // 只在锁内取 pc 快照，锁外再用 —— 不能用 lock_guard 把整段 rtc 调用圈进来。
    // 死锁链：Python 插件线程持 GIL 调 send_packet → dcReliableSnapshot() 取
    // m_signaling_mutex；而这里若持着同一把锁调 libdatachannel，它的
    // onStateChange 回调（另一线程）会走 handleConnectionLost → doExit →
    // PythonEventEngine::trigger → PyGILState_Ensure。于是「持锁等 GIL / 持 GIL
    // 等锁」闭环。shared_ptr 快照保证 pc 在锁外使用期间不会被 shutdown() 释放。
    std::shared_ptr<rtc::PeerConnection> pc;
    {
        std::lock_guard<std::mutex> lk(m_signaling_mutex);
        if (!m_pc) {
            LOG(LOG_SCRIPTING, "[TanLobbyGameCtx] received ", cmd, " but PC not ready, drop");
            return;
        }
        pc = m_pc;
    }

    try {
        if (cmd == "CONNECTRESPONSE") {
            LOG(LOG_SCRIPTING, "[TanLobbyGameCtx] handle CONNECTRESPONSE (answer)");
            m_connect_response_received.store(true, std::memory_order_release);
            pc->setRemoteDescription(rtc::Description(content, "answer"));
        }
        else if (cmd == "CANDIDATEADD") {
            LOG(LOG_SCRIPTING, "[TanLobbyGameCtx] handle CANDIDATEADD: ", content);
            pc->addRemoteCandidate(rtc::Candidate(content, "0"));
        }
        else {
            LOG(LOG_SCRIPTING, "[TanLobbyGameCtx] unknown signaling cmd: ", cmd);
        }
    }
    catch (const std::exception& e) {
        LOG(LOG_SCRIPTING, "[TanLobbyGameCtx] signaling exception: ", e.what());
    }
}

// 通用超时看门狗：4 个阶段（WS 连接 / TURN 配置 / CONNECTRESPONSE / WebRTC）共用。
// 语义：在 deadline 内每 poll_ms 轮询一次 done()，满足即退出；发现对象已析构 / m_closing /
// !m_running（require_running 时）即静默退出（表示流程被主动中止，不是超时）；到点仍未满足
// 则 doExit(event_name, exit_code)，或在该阶段给了 on_timeout 时改走降级动作。只持
// weak_ptr，绝不在析构路径上 join。
// ⚠ 每条看门狗**不再各起一条 detached 线程**：4 个阶段统一注册到全局
//   TimeoutWatchService，由同一条 tick 线程按各自 poll_ms 驱动（线程数 4 → 1）。
//   检查顺序与旧实现一致：done() 先于 m_closing/!m_running。
void TanLobbyGameCtx::runTimeoutWatcher(const TimeoutWatch& watch) {
    std::weak_ptr<TanLobbyGameCtx> weak_self = shared_from_this();
    const auto deadline = std::chrono::steady_clock::now()
        + std::chrono::milliseconds(watch.timeout_ms);

    TimeoutWatchService::instance().add(watch.poll_ms,
        [weak_self, watch, deadline]() -> bool {
            auto self = weak_self.lock();
            if (!self) return true;                    // 对象已析构 → 注销
            if (watch.done(*self)) {                   // 判据满足（与旧实现同优先级）
                LOG(LOG_SCRIPTING, "[TanLobbyGameCtx] ", watch.what,
                    " satisfied, timeout watcher exit");
                return true;
            }
            if (self->m_closing.load(std::memory_order_acquire)) return true;
            if (watch.require_running &&
                !self->m_running.load(std::memory_order_acquire)) return true;
            if (std::chrono::steady_clock::now() < deadline) return false;  // 未到点 → 继续轮询

            // 有 on_timeout 的阶段只降级、不判失败（TURN：超时后用空 ICE 列表继续）。
            if (watch.on_timeout) {
                LOG(LOG_WARN, "[TanLobbyGameCtx] ", watch.what, " timeout after ",
                    watch.timeout_ms, "ms, degrading instead of failing");
                watch.on_timeout(*self);
                return true;
            }

            LOG(LOG_ERROR, "[TanLobbyGameCtx] ", watch.what, " timeout after ", watch.timeout_ms, "ms");
            self->doExit(watch.event_name, watch.exit_code);
            return true;
        });
}

// Stage 1: WebSocket connect timeout
void TanLobbyGameCtx::startWsConnectTimeout() {
    runTimeoutWatcher(TimeoutWatch{
        "WebSocket connect", WS_CONNECT_TIMEOUT_MS, 200,
        [](const TanLobbyGameCtx& c) {
            return c.m_ws_connected.load(std::memory_order_acquire);
        },
        "on_nethernet_ws_timeout", EXIT_CODE_WS_CONNECT });
}

// Stage 2: TURN 配置等待。**不再致命**：到点后带空 ICE 列表把 PeerConnection 建起来，
// 让 host candidate 去试 —— 同局域网直连通常不需要中继，参考客户端也是这个行为。
// ⚠ require_running = false：onConnection() 可能早于 startUp() 对 m_running 的存储，
//   若仍检查 m_running 会在启动瞬间被静默注销，连接于是永久等待。
void TanLobbyGameCtx::startTurnConfigTimeout() {
    runTimeoutWatcher(TimeoutWatch{
        "TURN config", TURN_CONFIG_TIMEOUT_MS, 200,
        [](const TanLobbyGameCtx& c) {
            return c.m_turn_received.load(std::memory_order_acquire);
        },
        "on_nethernet_turn_timeout", EXIT_CODE_TURN_TIMEOUT,
        [](TanLobbyGameCtx& c) {
            // 先交换 m_turn_received：晚到的 Type=2 于是变成 no-op，
            // PeerConnection 不会被建第二次。
            if (c.m_turn_received.exchange(true)) return;
            LOG(LOG_WARN, "[TanLobbyGameCtx] no TURN config after ", TURN_CONFIG_TIMEOUT_MS,
                "ms, continuing without ICE servers (direct candidates may still work)");
            // ⚠ 在 tick 线程上就地建 PC：每条连接最多触发一次，耗时在毫秒级，
            //   远小于其它看门狗 200ms 的轮询粒度。
            c.setupPeerConnection("{}");
        },
        false });
}

// Stage 3: CONNECTRESPONSE timeout
void TanLobbyGameCtx::startConnectResponseTimeout() {
    m_connect_response_received.store(false, std::memory_order_release);
    runTimeoutWatcher(TimeoutWatch{
        "CONNECTRESPONSE", CONNECT_RESPONSE_TIMEOUT_MS, 100,
        [](const TanLobbyGameCtx& c) {
            return c.m_connect_response_received.load(std::memory_order_acquire);
        },
        "on_nethernet_connect_timeout", EXIT_CODE_WS_TIMEOUT });
}

// Stage 4: WebRTC connect timeout (ICE/DTLS/SCTP)
void TanLobbyGameCtx::startWebRtcTimeout() {
    runTimeoutWatcher(TimeoutWatch{
        "WebRTC connect", WEBRTC_CONNECT_TIMEOUT_MS, 200,
        [](const TanLobbyGameCtx& c) {
            return c.m_pc_connected.load(std::memory_order_acquire);
        },
        "on_nethernet_webrtc_timeout", EXIT_CODE_NetherNet_TIMEOUT });
}

// Stage 5: connection lost after established
void TanLobbyGameCtx::handleConnectionLost() {
    if (m_closing.load(std::memory_order_acquire)) return;
    if (m_connection_lost_reported.exchange(true)) return;

    LOG(LOG_ERROR, "[TanLobbyGameCtx] connection lost / closed unexpectedly");
    TanLobbyWriteStatus("nethernet-lost", "");
    doExit("on_nethernet_disconnected", EXIT_CODE_NetherNet_TIMEOUT);
}

void TanLobbyGameCtx::startUp(const std::string& nethernet_id_to,
    const std::string& nethernet_id_from,
    const std::string& token,
    const std::string& server_ip,
    int server_port,
    uint32_t user_id,
    const std::string& signaling_seed_b64,
    const std::string& signaling_ticket_b64) {
    // S54：token 是 base64 解出的 16 字节 AES-128 会话密钥（见下方 base64_decode），
    // 写进日志等于把密钥落盘，任何能读日志的人都能复用。日志只保留长度用于诊断。
    LOG(LOG_SCRIPTING,
        "[TanLobbyGameCtx] startUp - nethernet_id_to=", nethernet_id_to,
        ", nethernet_id_from=", nethernet_id_from,
        ", token=<redacted len=", token.size(), ">",
        ", server_ip=", server_ip,
        ", server_port=", server_port,
        ", user_id=", user_id,
        ", explicit_seed=", (!signaling_seed_b64.empty() && !signaling_ticket_b64.empty()));

    m_nethernet_id_to = nethernet_id_to;
    m_nethernet_id_from = nethernet_id_from;
    m_token = token;
    m_server_ip = server_ip;
    m_server_port = server_port;
    m_user_id = user_id;

    std::string b64_plain, b64_cipher;
    if (!signaling_seed_b64.empty() && !signaling_ticket_b64.empty()) {
        // 官方 Tan Lobby 流程（启动器按原始 token 算好 seed/ticket）：
        // 直接使用，不再从 MD5 token 现场派生 —— 两者用的 AES key 不同，
        // 混用会让信令校验失败。
        std::string seed_raw = Base64Cpp::base64_decode(signaling_seed_b64);
        std::string ticket_raw = Base64Cpp::base64_decode(signaling_ticket_b64);
        // seed 恒为 16 字节；ticket 是 PKCS#7 补块后的 AES-ECB 结果：
        // FunAuth 返回 32 字节，旧版现场派生是 16 字节（无补块）。两者都接受，
        // 按原样编码进 URL —— 不能截断成 16，否则与官方 ticket 长度不一致。
        if (seed_raw.size() != 16 || (ticket_raw.size() != 16 && ticket_raw.size() != 32)) {
            LOG(LOG_ERROR, "[TanLobbyGameCtx] explicit signaling seed/ticket length mismatch: seed=",
                seed_raw.size(), ", ticket=", ticket_raw.size(), ", expected seed=16 ticket=16|32");
            doExit("on_nethernet_token_invalid", EXIT_CODE_WS_CONNECT);
            return;
        }
        b64_plain = to_url_safe(Base64Cpp::base64_encode((const uint8_t*)seed_raw.data(), 16));
        b64_cipher = to_url_safe(Base64Cpp::base64_encode((const uint8_t*)ticket_raw.data(), ticket_raw.size()));
    }
    else {
        std::string key_raw = Base64Cpp::base64_decode(token);
        if (key_raw.size() != 16) {
            // 原来只是 return：m_running 保持 false、不排 WS 连接看门狗、也不上报事件，
            // 于是上层永远等不到结果（静默挂死）。这里与其它握手失败同口径 —— 报事件
            // 并按连接失败退出（doExit 内部会走 on_nethernet_* 事件 + 可选进程退出）。
            LOG(LOG_ERROR, "[TanLobbyGameCtx] decoded token length=", key_raw.size(), ", expected 16");
            doExit("on_nethernet_token_invalid", EXIT_CODE_WS_CONNECT);
            return;
        }
        uint8_t key[16];
        std::memcpy(key, key_raw.data(), 16);

        uint8_t plain[16];
        random_bytes(plain, 16);
        uint8_t cipher[16];
        if (!aes_ecb_128_encrypt_block(key, plain, cipher)) {
            LOG(LOG_ERROR, "[TanLobbyGameCtx] AES-128-ECB encryption failed");
            doExit("on_nethernet_token_invalid", EXIT_CODE_WS_CONNECT);
            return;
        }
        b64_plain = to_url_safe(Base64Cpp::base64_encode(plain, 16));
        b64_cipher = to_url_safe(Base64Cpp::base64_encode(cipher, 16));
    }

    std::string path = "/" + m_nethernet_id_from
        + "/" + std::to_string(m_user_id)
        + "/" + b64_plain
        + "/" + b64_cipher;
    // 日志脱敏：路径末两段是一次性握手套（plain 是 16 字节随机数，cipher 是它用 token
    // 派生的 AES-128-ECB 密文），持有这行日志即可在有效窗口内重放整条认证 URL；而排查
    // 连接问题只需要「连到谁 / 路径结构对不对 / 两段长度对不对」，不需要原文。故只打
    // 首 4 字符与长度 —— 足以看出 token 有没有解开、URL-safe 编码有没有生效。
    LOG(LOG_SCRIPTING, "[TanLobbyGameCtx] full url=ws://", server_ip, ":", server_port,
        "/", m_nethernet_id_from, "/", m_user_id,
        "/", b64_plain.substr(0, 4), "***(len=", b64_plain.size(), ")",
        "/", b64_cipher.substr(0, 4), "***(len=", b64_cipher.size(), ")");
    TanLobbyWriteStatus("nethernet-ws-connect",
        server_ip + ":" + std::to_string(server_port) + " path=" + path);

    std::shared_ptr<WebSocketClient> ws;
    {
        std::lock_guard<std::mutex> lk(m_ws_mutex);
        m_ws_client = std::make_shared<WebSocketClient>(
            server_ip, server_port, "Minecraft-Bedrock", path,
            "NeteaseSignalingAuthToken");
        ws = m_ws_client;   // 锁内取快照，后续在锁外使用，避免与 shutdown() 竞争
    }

    // connect() 通过 shared_ptr 自我引用把本对象钉住到回调生命周期结束
    // （与项目其它回调注册一致的做法），避免回调在对象析构后触发。
    auto self = shared_from_this();
    bool ok = ws->connect(
        [self](const std::string& content, size_t size) { self->onDataReceived(content, size); },
        [self](bool connected) { self->onConnection(connected); }
    );
    LOG(LOG_SCRIPTING, "[TanLobbyGameCtx] connect() returned ", ok);

    m_initialized = true;
    // 由各看门狗线程读取，必须是原子量
    m_running.store(ok, std::memory_order_release);

    if (ok) {
        startWsConnectTimeout();
    }
}

std::shared_ptr<TanLobbyGameCtx> TanLobbyGameCtx::create(bool disout) {
    LOG(LOG_SCRIPTING, "[TanLobbyGameCtx] create() factory called");
    return std::make_shared<TanLobbyGameCtx>(disout);
}

void register_tan_lobby_game_module() {
    static bool registered = false;
    if (registered) return;
    registered = true;
    if (Params::logger) {
        rtc::InitLogger(rtc::LogLevel::Debug);
    }
    LOG(LOG_SCRIPTING, "[PythonRuntime] Registering tan_lobby_game_clicpp_wrapper module...");
    // pybind11 2.13 placement-news the PyModuleDef onto the passed pointer, so a
    // nullptr here would write to address 0 and crash. Pass a real allocation.
    py::module m = py::module::create_extension_module(
        "tan_lobby_game_clicpp_wrapper", "Tan Lobby Game C++ Wrapper", new PyModuleDef());

    py::class_<TanLobbyGameCtx, std::shared_ptr<TanLobbyGameCtx>>(m, "TanLobbyGameCtx")
        .def("startUp", &TanLobbyGameCtx::startUp,
            py::arg("nethernet_id_to"),
            py::arg("nethernet_id_from"),
            py::arg("token"),
            py::arg("server_ip"),
            py::arg("server_port"),
            py::arg("user_id"),
            py::arg("signaling_seed_b64") = "",
            py::arg("signaling_ticket_b64") = "")
        .def("__repr__", [](const TanLobbyGameCtx&) { return std::string("<TanLobbyGameCtx>"); });

    m.def("create", &TanLobbyGameCtx::create, py::arg("disout") = false);
    py::module::import("sys").attr("modules")["tan_lobby_game_clicpp_wrapper"] = m;
    LOG(LOG_SCRIPTING, "[PythonRuntime] tan_lobby_game_clicpp_wrapper registered!");
}
