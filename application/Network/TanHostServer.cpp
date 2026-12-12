#include "Network/TanHost.h"

#include "Core/CrashGuard.h"
#include "Core/Logger.h"
#include "Core/StartupParams.h"
#include "Crypto/AES_GCM.h"
#include "Crypto/Base64Cpp.h"
#include "Crypto/BinaryWriter.h"
#include "Crypto/ECC.h"
#include "Crypto/ECDSA.h"
#include "Crypto/EasyUtils.h"
#include "Crypto/Sha256Utils.h"
#include "Crypto/ZlibStreamCompressor.h"
#include <openssl/bn.h>
#include <openssl/ecdsa.h>
#include <openssl/rand.h>
#include <openssl/x509.h>
#include "Network/WebSocketVirtualWrapper.h"
#include "Network/TanCodec.h"
#include "Network/TanApi.h"

#include <RakPeer.h>
#include <RakPeerInterface.h>
#include <RakSleep.h>
#include <RakNetTypes.h>
#include <MessageIdentifiers.h>

#include <rtc/rtc.hpp>
#include <json/json.h>

// ⚠ 必须放在所有会带 Windows SDK 头（windows.h / rpcndr.h）的第三方头之后：
// PacketBase.h 里有 `using namespace std;`，而 rpcndr.h 里的全局 `byte` typedef
// 会与 std::byte 冲突（C2872），只有这些 SDK 头解析完后再引入才安全。
#include "Core/LoginAuth.h"
#include "Crypto/PacketCompression.h"
#include "Packets/ClientCacheStatus.h"
#include "Packets/Disconnect.h"
#include "Packets/LoginPacket.h"
#include "Packets/NetworkSettings.h"
#include "Packets/ResourcePackClientResponse.h"
#include "Packets/Transfer.h"
#include "Packets/Text.h"

// 全局协议号（application.cpp 定义）。房主进程按建房版本设置，供 Text 线格式选择。
extern unsigned int MinecraftBedrockProtocolVersion;

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <regex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <conio.h>
#endif

#include "Network/TanBridgeTarget.h"
#include "Network/TanHostConfig.h"
#include "Network/TanHostRuntime.h"
#include "Network/TanHostUtil.h"
#include "Network/TanRoom.h"

#include "Network/TanHostServer.h"
#include "Network/TanHostGuest.h"
#include "Network/TanHostSessionCodec.h"

namespace tanhost {

//  房主的 NetherNet 监听 + 最小 MC 服务端会话

class HostServerImpl final : public HostServer,
                             public std::enable_shared_from_this<HostServerImpl> {
public:
    explicit HostServerImpl(const HostConfig& cfg) : m_cfg(cfg) {
        m_forward_delay_seconds.store(cfg.forward_delay_seconds, std::memory_order_relaxed);
        m_manual_forward.store(cfg.forward_manual, std::memory_order_relaxed);
        m_path = "/" + m_cfg.host_nid
            + "/" + std::to_string(m_cfg.user_unique_id)
            + "/" + m_cfg.signing_seed_b64
            + "/" + m_cfg.signing_ticket_b64;
        // 插件宿主：发包/转服/踢出都转到下面的实现，插件本身不碰网络状态。
        m_api.Bind(
            [this](const std::string& nid, uint16_t id, const std::vector<uint8_t>& payload) {
                return (int)SendRaw(nid, id, payload);
            },
            [this](const std::string& nid, const std::string& host, int port) {
                return TransferOneByNid(nid, host, port) ? 1 : 0;
            },
            [this](const std::string& nid) {
                return KickOneByNid(nid) ? 1 : 0;
            },
            [this]() { return SnapshotGuests(); },
            [this](const std::string& nid, const std::string& message) {
                return SendText(nid, message);
            },
            [this]() { return RoomSnapshot(); },
            [this](const std::string& message) { HostPrint(message); });
    }

    // 启动器「主动转服」开关：开 = 玩家发出数据包后自动转服。
    void SetAutoTransfer(bool on) override { m_auto_transfer.store(on, std::memory_order_release); }

    // 桥接模式：StartGame 后延迟转发秒数（0 = 立即转发）。运行期可改，对新进玩家生效。
    void SetForwardDelaySeconds(int seconds) override {
        seconds = (std::max)(0, (std::min)(seconds, 30));
        m_forward_delay_seconds.store(seconds, std::memory_order_release);
        if (m_manual_forward.load(std::memory_order_acquire)) {
            HostPrint("已设置自动转发延迟 " + std::to_string(seconds) + " 秒（当前为手动模式）");
        }
        else if (seconds > 0) {
            HostPrint("已切换为：先进入世界，之后的数据包延迟 " + std::to_string(seconds)
                      + " 秒自动转发");
        }
        else {
            HostPrint("已切换为：进入世界后立即转发全部数据包");
        }
    }

    // 手动模式：玩家进入世界后挂起后续数据，直到 OpenForward 放行。
    void SetManualForward(bool on) override {
        m_manual_forward.store(on, std::memory_order_release);
        if (on) {
            HostPrint("已切换为：手动转发（玩家进入世界后挂起，启动器点「开始转发」才继续）");
        }
        else {
            HostPrint("已切换为：自动转发（进入世界后延迟 "
                      + std::to_string(m_forward_delay_seconds.load(std::memory_order_acquire))
                      + " 秒转发）");
        }
    }

    // 手动放行：立即把挂起的后续数据包放给客人（nid 为空/"*" = 全体）。
    size_t OpenForward(const std::string& nid) override {
        if (!BridgeEnabled()) {
            HostPrint("非桥接模式没有目标服务器连接");
            return 0;
        }
        auto targets = CollectGuests(nid);
        size_t n = 0;
        for (auto& st : targets) {
            if (!st->target || st->target_detached.load(std::memory_order_acquire)) continue;
            if (!st->target->Ready()) continue;   // 还没进入世界：没有可放行的数据
            st->target->OpenForwardGate();
            ++n;
            LOG(LOG_INFO, "[TanHost] 桥接[", st->from, "] 手动开始转发");
        }
        HostPrint("已开始转发 " + std::to_string(n) + " 名玩家的后续数据包");
        return n;
    }

    // 桥接模式：把每个客人的数据包原样转发到局域网 Bedrock 服务器。
    // 只有显式配置了 bridge_host/bridge_port（或 tan_host_bridge.json）才开启；
    // 未开启时一切走原来的「房间最小会话 + Transfer」路径。
    bool BridgeEnabled() const { return !m_cfg.bridge_host.empty() && m_cfg.bridge_port > 0; }

    // 主动转服模式下，等玩家真正发出数据包后再下发（不在开关切换瞬间瞎发，也不依赖超时）。
    //
    // ⚠ 两道整流：
    //   ① 成功转服后立即置 transfer_sent，不再走下面的路径；
    //   ② 失败时按 3 秒节流重试。原来这里**每个包**都调一次
    //      TransferOne，而默认重载里又 LoadPlayerTransfers()（每次读一遍
    //      tan_host_players.json + JSON 解析）⇒ 目标为空时按 20/s/人 的频率打磁盘。
    void MaybeAutoTransfer(const std::shared_ptr<HostGuest>& st) {
        if (BridgeEnabled()) return;   // 桥接模式不参与 Transfer
        if (!m_auto_transfer.load(std::memory_order_acquire)) return;
        const auto now = std::chrono::steady_clock::now();
        {
            std::lock_guard<std::mutex> lk(st->mu);
            if (!st->spawned || st->transfer_sent) return;
            if (st->transfer_retry_at != std::chrono::steady_clock::time_point{} &&
                now < st->transfer_retry_at) return;
            st->transfer_retry_at = now + std::chrono::seconds(3);   // 先占位，防多线程同时进来
        }
        if (TransferOne(st)) {
            std::lock_guard<std::mutex> lk(st->mu);
            st->transfer_sent = true;
        }
    }

    // 目标解析：显式参数 > 插件目标 > 每玩家配置 > 全局目标文件/建房参数。
    bool TransferOne(const std::shared_ptr<HostGuest>& st,
                     const std::string& host, int port,
                     const std::map<std::string, std::pair<std::string, int>>& per_player) {
        std::string h = host;
        int p = port;
        if (h.empty() && m_api.CachedTarget(st->from, &h, &p)) {
            return SendTransfer(st, h, p);
        }
        if (h.empty()) {
            auto it = per_player.find(st->from);
            if (it != per_player.end()) {
                h = it->second.first;
                p = it->second.second;
            }
        }
        return SendTransfer(st, h, p);
    }

    bool TransferOne(const std::shared_ptr<HostGuest>& st,
                     const std::string& host = std::string(), int port = 0) {
        return TransferOne(st, host, port, LoadPlayerTransfers());
    }

    // 启动器「转服配置」：只转指定 NID 的玩家。
    bool TransferOneByNid(const std::string& nid, const std::string& host, int port) override {
        std::shared_ptr<HostGuest> st;
        {
            std::lock_guard<std::mutex> lk(m_guests_mutex);
            for (auto& kv : m_guests) {
                if (kv.second->from == nid) { st = kv.second; break; }
            }
        }
        if (!st) {
            HostPrint("指定玩家不在房间：" + nid);
            return false;
        }
        return TransferOne(st, host, port);
    }

    // 给单个玩家发 Disconnect(id=5)：踢出与房间关闭共用。
    bool SendDisconnectPacket(const std::shared_ptr<HostGuest>& st, int reason,
                              const std::string& message) {
        Disconnect pkt;
        pkt.reason = reason;   // DisconnectFailReason
        pkt.hideDisconnectReason = false;
        pkt.message = message;
        pkt.filteredMessage = message;
        std::vector<uint8_t> payload;
        auto serialized = pkt.Serializ();   // 已包含 varint(id)
        if (!serialized.empty() && serialized[0] == (uint8_t)IDDisconnect) {
            payload.assign(serialized.begin() + 1, serialized.end());
        }
        else {
            payload.assign(serialized.begin(), serialized.end());
        }
        return SendMc(st, McMessage(McContent(5, payload)));
    }

    // 按 NID 收集目标（nid 为空或 "*" = 全体在线玩家）。
    std::vector<std::shared_ptr<HostGuest>> CollectGuests(const std::string& nid) {
        std::vector<std::shared_ptr<HostGuest>> out;
        std::lock_guard<std::mutex> lk(m_guests_mutex);
        const bool all = nid.empty() || nid == "*";
        out.reserve(m_guests.size());
        for (auto& kv : m_guests) {
            if (all || kv.second->from == nid) out.push_back(kv.second);
        }
        return out;
    }

    // 房间关闭：先给所有在线玩家发 Disconnect，再拆 WebRTC 通道。
    size_t DisconnectGuests(const std::string& message, int reason) {
        // 桥接模式的本地会话同样是明文+压缩通道，Disconnect 可以正常解析，
        // 因此不再跳过，统一走玩家断开流程。
        return DisconnectPlayers(std::string(), reason, message);
    }

    // 断开玩家（单个/全体）：先下发 Disconnect(5)，延迟 200ms 后关闭通道。
    // 返回匹配到的玩家数（Disconnect 未投递也会强制关闭通道，保证真正断开）。
    size_t DisconnectPlayers(const std::string& nid, int reason,
                             const std::string& message) override {
        auto targets = CollectGuests(nid);
        if (targets.empty()) {
            HostPrint((nid.empty() || nid == "*")
                          ? "当前没有在线玩家"
                          : ("指定玩家不在房间：" + nid));
            return 0;
        }
        size_t delivered = 0;
        for (auto& st : targets) {
            if (SendDisconnectPacket(st, reason, message)) ++delivered;
            std::shared_ptr<rtc::DataChannel> dc;
            std::shared_ptr<rtc::PeerConnection> pc;
            {
                std::lock_guard<std::mutex> lk(st->mu);
                dc = st->reliable;
                pc = st->pc;
            }
            // pc 关闭后 onStateChange 会从 m_guests 摘除该客人；延迟关闭是为了让
            // SCTP 先把刚排队的 Disconnect 发出去。
            std::thread([dc, pc] {
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
                if (dc) { try { dc->close(); } catch (...) {} }
                if (pc) { try { pc->close(); } catch (...) {} }
            }).detach();
        }
        LOG(LOG_INFO, "[TanHost] 断开玩家：匹配 ", targets.size(), " 名，Disconnect 投递 ",
            delivered);
        HostPrint("已断开 " + std::to_string(targets.size()) + " 名玩家"
                  + (delivered < targets.size() ? "（部分 Disconnect 未投递，已直接关闭通道）" : ""));
        return targets.size();
    }

    // 踢出指定玩家：下发 Disconnect(5, reason=kicked) 并关闭通道。
    bool KickOneByNid(const std::string& nid) override {
        const size_t n = DisconnectPlayers(nid, 55, "你已被 Server 踢出房间");
        if (n == 0) return false;
        LOG(LOG_INFO, "[TanHost] kicked ", nid);
        return true;
    }

    // 启动器「主动转服」：立刻给所有在线客人下发 Transfer。
    // 目标优先取每玩家配置（tan_host_players.json），没有则用建房时的全局目标。
    void TransferAllNow(const std::string& host, int port) override {
        if (BridgeEnabled()) {
            HostPrint("桥接模式不支持 Transfer（客人已在目标服务器会话中）");
            return;
        }
        std::vector<std::shared_ptr<HostGuest>> guests;
        {
            std::lock_guard<std::mutex> lk(m_guests_mutex);
            guests.reserve(m_guests.size());
            for (auto& kv : m_guests) guests.push_back(kv.second);
        }
        if (guests.empty()) {
            HostPrint("主动转服：当前没有在线玩家");
            return;
        }
        const auto per_player = LoadPlayerTransfers();
        size_t sent = 0;
        for (auto& st : guests) {
            if (TransferOne(st, host, port, per_player)) ++sent;
        }
        HostPrint("主动转服：已向 " + std::to_string(sent) + " 名玩家下发 Transfer");
    }

    // 插件/启动器下发原始包（nid 为空或 "*" 表示全体），走与正常回包相同的压缩通道。
    // 桥接模式下客人本地仍是明文+压缩会话，可以注入；但客人的回包会转给目标服务器，
    // 注入非常规包可能让目标会话状态异常，属手动高级操作。
    size_t SendRaw(const std::string& nid, uint32_t id,
                   const std::vector<uint8_t>& payload) {
        std::vector<std::shared_ptr<HostGuest>> targets;
        {
            std::lock_guard<std::mutex> lk(m_guests_mutex);
            const bool all = nid.empty() || nid == "*";
            for (auto& kv : m_guests) {
                if (all || kv.second->from == nid) targets.push_back(kv.second);
            }
        }
        if (targets.empty()) {
            HostPrint("插件发包：指定玩家不在房间：" + nid);
            return 0;
        }
        size_t ok = 0;
        for (auto& st : targets) {
            if (SendMc(st, McMessage(McContent(id, payload)))) ++ok;
        }
        return ok;
    }

    size_t SendPacketToPlayers(const std::string& nid, uint32_t packet_id,
                               const std::vector<uint8_t>& payload) override {
        return SendRaw(nid, packet_id, payload);
    }

    size_t SendTextToPlayers(const std::string& nid, const std::string& message) override {
        return (size_t)SendText(nid, message);
    }

    // ---- 玩家与目标服务器的连接控制（仅桥接模式）----

    // 只拆客人 -> 目标服务器的桥接会话；客人仍留在房间里，可随时重连目标。
    size_t DisconnectTargets(const std::string& nid, const std::string& message) override {
        if (!BridgeEnabled()) {
            HostPrint("非桥接模式没有目标服务器连接");
            return 0;
        }
        auto targets = CollectGuests(nid);
        if (targets.empty()) {
            HostPrint((nid.empty() || nid == "*") ? "当前没有在线玩家"
                                                  : ("指定玩家不在房间：" + nid));
            return 0;
        }
        const std::string notice = message.empty()
            ? "已断开与目标服务器的连接，请等待房主重连" : message;
        size_t n = 0;
        for (auto& st : targets) {
            if (!st->target) continue;
            if (st->target_detached.exchange(true, std::memory_order_acq_rel)) continue;
            st->target->RequestStop();   // 不 join：目标线程自行退出
            // 提示走客人本地会话：桥接模式下同样是明文+压缩通道，客户端能正常显示。
            SendText(st->from, notice);
            ++n;
            LOG(LOG_INFO, "[TanHost] 桥接[", st->from, "] 已手动断开目标服务器连接");
        }
        LOG(LOG_INFO, "[TanHost] 断开目标连接：", n, " 名玩家（客人仍留在房间）");
        HostPrint("已断开 " + std::to_string(n) +
                  " 名玩家的目标服务器连接（玩家仍在房间里，可重连）");
        return n;
    }

    // 为目标服务器重建会话：host/port 缺省时用建房时的桥接目标。
    size_t ReconnectTargets(const std::string& nid, const std::string& host, int port) override {
        if (!BridgeEnabled()) {
            HostPrint("非桥接模式没有目标服务器连接");
            return 0;
        }
        std::string h = host;
        int p = port;
        if (h.empty()) h = m_cfg.bridge_host;
        if (p <= 0 || p > 65535) p = m_cfg.bridge_port;
        if (h.empty() || p <= 0 || p > 65535) {
            HostPrint("重连目标失败：目标地址不合法");
            return 0;
        }
        auto targets = CollectGuests(nid);
        if (targets.empty()) {
            HostPrint((nid.empty() || nid == "*") ? "当前没有在线玩家"
                                                  : ("指定玩家不在房间：" + nid));
            return 0;
        }
        size_t n = 0;
        for (auto& st : targets) {
            if (st->player_name.empty()) {
                LOG(LOG_WARN, "[TanHost] 桥接[", st->from, "] 尚未完成登录，无法重连目标");
                continue;
            }
            // 只读共享指针：重连在原对象上重建会话，不替换 st->target
            //（客人消息线程/TickLoop 会并发读它）。
            std::shared_ptr<BridgeTargetSession> target = st->target;
            if (!target) {
                LOG(LOG_WARN, "[TanHost] 桥接[", st->from, "] 尚未建立目标会话，无法重连");
                continue;
            }
            // Restart 期间旧会话会短暂处于 Lost 状态：先屏蔽 SweepLostBridges，
            // 重建完成后再允许它按真实状态回收客人。
            st->target_detached.store(true, std::memory_order_release);
            target->Restart(h, p);
            const std::string skin = st->client_skin_json.empty()
                ? LoadBridgeSkinData() : st->client_skin_json;
            target->SetLoginInfo(st->player_name, skin);
            st->target_detached.store(false, std::memory_order_release);
            ++n;
            LOG(LOG_INFO, "[TanHost] 桥接[", st->from, "] 重连目标服务器 ", h, ":", p);
        }
        HostPrint("已重连 " + std::to_string(n) + " 名玩家 -> " + h + ":"
                  + std::to_string(p));
        return n;
    }

    // 以客人身份向目标服务器注入一个原始包（需目标会话已就绪）。
    size_t SendPacketToTargets(const std::string& nid, uint32_t packet_id,
                               const std::vector<uint8_t>& payload) override {
        if (!BridgeEnabled()) {
            HostPrint("非桥接模式没有目标服务器连接");
            return 0;
        }
        auto targets = CollectGuests(nid);
        size_t ok = 0;
        for (auto& st : targets) {
            if (!st->target || st->target_detached.load(std::memory_order_acquire)
                || st->target->Lost() || !st->target->Ready()) {
                continue;
            }
            std::vector<uint8_t> message = McMessage(McContent(packet_id, payload));
            st->target->SendToServer(std::move(message));
            ++ok;
        }
        HostPrint("向目标服务器发包 id=" + std::to_string(packet_id) + "，成功 "
                  + std::to_string(ok) + " 人");
        return ok;
    }

    // 插件/启动器发聊天消息（Text 包 type=1 Chat），走正常压缩通道。
    // type=1 是最稳定的出站布局（与客户端聊天上行同构），颜色码也能正常渲染。
    int SendText(const std::string& nid, const std::string& message) {
        if (message.empty()) return 0;
        Text pkt;
        pkt.type = 1;                      // Chat
        pkt.needs_translation = false;
        pkt._data = "Server";              // 发送者名
        pkt._data2 = message;              // 正文
        const std::vector<uint8_t> raw = pkt.Serializ();   // 含 varint 包 ID
        size_t pos = 0;
        uint32_t packet_id = 0;
        if (!ReadVarUInt(raw, pos, &packet_id) || packet_id != 9) {
            HostPrint("插件发消息失败：Text 包序列化异常");
            return 0;
        }
        // 排障留痕：每次出站 Text 记录协议号与原文前 96 字节。
        {
            const std::string hex = TextWireHex(raw, 96);
            FILE* f = std::fopen("tan_host.text.log", "a");
            if (f) {
                std::fprintf(f, "protocol=%u nid=%s size=%zu hex=%s\n",
                             MinecraftBedrockProtocolVersion, nid.c_str(),
                             raw.size(), hex.c_str());
                std::fclose(f);
            }
        }
        const std::vector<uint8_t> payload(raw.begin() + (std::ptrdiff_t)pos, raw.end());
        return (int)SendRaw(nid, 9, payload);
    }

    // 插件宿主用的在线玩家快照（NID + Tan 分配的 player id）。
    std::vector<TanApi::Guest> SnapshotGuests() {
        std::vector<TanApi::Guest> out;
        std::lock_guard<std::mutex> lk(m_guests_mutex);
        out.reserve(m_guests.size());
        for (auto& kv : m_guests) {
            TanApi::Guest g;
            g.nid = kv.second->from;
            {
                std::lock_guard<std::mutex> plk(m_nid_player_mutex);
                auto it = m_nid_player.find(g.nid);
                if (it != m_nid_player.end()) g.player_id = it->second;
            }
            out.push_back(std::move(g));
        }
        return out;
    }

    TanApi::RoomInfo RoomSnapshot() {
        TanApi::RoomInfo info;
        info.room_id = m_cfg.room_id;
        info.host_nid = m_cfg.host_nid;
        info.game_version = m_cfg.game_version;
        return info;
    }

    // 记录 Tan 侧分配的玩家数字 ID（TanNewGuestResponse），供启动器配置页展示。
    void NoteGuestPlayer(const std::string& nid, uint32_t player_id) override {
        {
            std::lock_guard<std::mutex> lk(m_nid_player_mutex);
            m_nid_player[nid] = player_id;
        }
        m_guests_dirty.store(true, std::memory_order_release);
    }

    uint32_t PlayerIdOf(const std::string& nid) {
        std::lock_guard<std::mutex> lk(m_nid_player_mutex);
        auto it = m_nid_player.find(nid);
        return it == m_nid_player.end() ? 0 : it->second;
    }

    // 覆盖写在线玩家列表（启动器「转服配置」对话框读取）。
    void WriteGuestsFile() {
        Json::Value root(Json::objectValue);
        Json::Value arr(Json::arrayValue);
        {
            std::lock_guard<std::mutex> lk(m_guests_mutex);
            for (auto& kv : m_guests) {
                Json::Value g(Json::objectValue);
                g["nid"] = kv.second->from;
                g["conn"] = kv.second->conn_id;
                uint32_t player_id = 0;
                {
                    std::lock_guard<std::mutex> plk(m_nid_player_mutex);
                    auto it = m_nid_player.find(kv.second->from);
                    if (it != m_nid_player.end()) player_id = it->second;
                }
                if (player_id) g["player"] = (Json::UInt)player_id;
                if (BridgeEnabled()) {
                    std::string state = "none";
                    if (kv.second->target) {
                        if (kv.second->target_detached.load(std::memory_order_acquire)) {
                            state = "detached";   // 手动断开目标连接，客人仍在房间
                        }
                        else if (kv.second->target->Lost()) {
                            state = "lost";
                        }
                        else if (kv.second->target->Ready()) {
                            state = "ready";
                        }
                        else {
                            state = "login";
                        }
                    }
                    g["target"] = state;
                }
                arr.append(g);
            }
        }
        root["players"] = arr;
        // 桥接模式每秒刷新一次状态：内容没变化时不再落盘（避免空闲时每秒写文件）。
        Json::StreamWriterBuilder b;
        b["indentation"] = "";
        const std::string serialized = Json::writeString(b, root);
        if (serialized == m_last_guests_json) return;
        m_last_guests_json = serialized;
        WriteJsonFile("tan_host.guests", root);
    }

    bool Start(std::string* err) override {
        m_running.store(true, std::memory_order_release);
        // 插件：plugins/*.py，由宿主内嵌 Python 加载（不影响普通进服模式的 scripts/）。
        const size_t plugins = m_api.LoadPlugins("plugins");
        if (plugins > 0) {
            HostPrint("已加载 " + std::to_string(plugins) + " 个转服插件（plugins/*.py）");
        }
        m_api.OnRoomStart(m_cfg.room_id, m_cfg.host_nid);
        WriteHostStatus("signaling-connect",
                        m_cfg.signaling_ip + ":" + std::to_string(m_cfg.signaling_port));
        if (!ConnectWs(err)) {
            m_running.store(false, std::memory_order_release);
            return false;
        }
        // 等 WS 真正连上（信令不可用的话，房间虽建好但没人能连进来）。
        {
            std::unique_lock<std::mutex> lk(m_ws_state_mutex);
            m_ws_state_cv.wait_for(lk, std::chrono::seconds(6), [this] {
                return m_ws_connected.load(std::memory_order_acquire)
                    || !m_running.load(std::memory_order_acquire);
            });
        }
        if (!m_ws_connected.load(std::memory_order_acquire)) {
            if (err) *err = "信令 WebSocket 连接超时（" + m_cfg.signaling_ip + ":"
                            + std::to_string(m_cfg.signaling_port) + "）";
            m_running.store(false, std::memory_order_release);
            return false;
        }
        m_thread = std::thread([self = shared_from_this()] { self->TickLoop(); });
        return true;
    }

    void Stop() override {
        if (!m_running.exchange(false, std::memory_order_acq_rel)) {
            // 已经停过：仍需保证线程回收
        }
        m_ws_state_cv.notify_all();
        m_turn_cv.notify_all();
        if (m_thread.joinable()) m_thread.join();

        m_api.OnRoomStop();

        // 房间关闭：先给在线玩家发 Disconnect(id=5, reason=106 server_shutdown)，稍等落包后再拆通道。
        if (DisconnectGuests("房间已关闭", 106) > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
        }

        std::shared_ptr<WebSocketClient> ws;
        {
            std::lock_guard<std::mutex> lk(m_ws_mutex);
            ++m_ws_gen;   // 让关停过程中的旧回调全部失效
            ws = m_ws;
            m_ws.reset();
        }
        if (ws) {
            try { ws->disconnect(); } catch (...) {}
        }

        std::map<std::string, std::shared_ptr<HostGuest>> guests;
        {
            std::lock_guard<std::mutex> lk(m_guests_mutex);
            guests.swap(m_guests);
            m_pending_candidates.clear();
        }
        for (auto& kv : guests) {
            auto st = kv.second;
            if (st->pc) {
                try { st->pc->close(); } catch (...) {}
            }
            // reliable 会被 onDataChannel 回调并发改写，锁内取快照再 close。
            std::shared_ptr<rtc::DataChannel> dc;
            {
                std::lock_guard<std::mutex> lk(st->mu);
                dc = st->reliable;
            }
            if (dc) {
                try { dc->close(); } catch (...) {}
            }
        }
        m_api.Unload();   // 回调已停止，可以安全卸载 DLL
    }

private:
    bool ConnectWs(std::string* err) {
        std::shared_ptr<WebSocketClient> old;
        {
            std::lock_guard<std::mutex> lk(m_ws_mutex);
            old = m_ws;
        }
        if (old) {
            try { old->disconnect(); } catch (...) {}
        }

        auto ws = std::make_shared<WebSocketClient>(
            m_cfg.signaling_ip, m_cfg.signaling_port,
            "Minecraft-Bedrock", m_path, "NeteaseSignalingAuthToken");
        const uint64_t gen = ++m_ws_gen;
        {
            std::lock_guard<std::mutex> lk(m_ws_mutex);
            m_ws = ws;
        }
        auto self = shared_from_this();
        const bool ok = ws->connect(
            [self, gen](const std::string& content, size_t size) {
                self->OnWsData(content, size, gen);
            },
            [self, gen](bool connected) {
                self->OnWsConnection(connected, gen);
            });
        if (!ok) {
            if (err) *err = "创建信令 WebSocket 失败";
            std::lock_guard<std::mutex> lk(m_ws_mutex);
            if (m_ws == ws) m_ws.reset();
            return false;
        }
        return true;
    }

    void OnWsConnection(bool connected, uint64_t gen) {
        if (gen != m_ws_gen.load(std::memory_order_acquire)) return;
        {
            // 与 Start() 的等待同锁：避免「检查完谓词、还没进 wait」时丢失通知。
            std::lock_guard<std::mutex> lk(m_ws_state_mutex);
            m_ws_connected.store(connected, std::memory_order_release);
        }
        m_ws_state_cv.notify_all();
        if (!connected) {
            WriteHostStatus("signaling-closed", "将自动重连");
            LOG(LOG_ERROR, "[TanHost] signaling websocket closed, will retry");
            return;
        }
        WriteHostStatus("signaling-open", m_cfg.signaling_ip + ":"
                        + std::to_string(m_cfg.signaling_port));
        HostPrint("信令已连接，等待玩家进入房间");

        {
            std::lock_guard<std::mutex> lk(m_ice_mutex);
            m_have_turn = false;
        }
        // 具体排期由 TickLoop 决定（网格线程只写标志，避免跨线程改 time_point）。
        m_ws_just_connected.store(true, std::memory_order_release);

        Json::Value r;
        r["ok"] = true;
        r["phase"] = "hosting";
        r["room_id"] = (Json::UInt)m_cfg.room_id;
        r["host_nethernet_id"] = m_cfg.host_nid;
        r["signaling_ip"] = m_cfg.signaling_ip;
        r["signaling_port"] = m_cfg.signaling_port;
        r["transfer_host"] = m_cfg.transfer_host;
        r["transfer_port"] = m_cfg.transfer_port;
        WriteHostResult(r);
    }

    void OnWsData(const std::string& content, size_t size, uint64_t gen) {
        if (gen != m_ws_gen.load(std::memory_order_acquire)) return;
        LOG(LOG_VERBOSE, "[TanHost] ws recv ", size, " bytes");
        Json::Value root;
        if (!ParseJson(content, root) || !root.isObject()) {
            LOG(LOG_WARN, "[TanHost] signaling message is not JSON");
            return;
        }
        const std::string from = root["From"].isString() ? root["From"].asString() : "";
        const std::string message = root["Message"].isString() ? root["Message"].asString() : "";
        if (from == "signalingServer") {
            HandleTurnConfig(message);
            return;
        }
        const int type = root["Type"].isInt() ? root["Type"].asInt() : -1;
        if (type == 2) {
            HandleTurnConfig(message);
        }
        else if (type == 1) {
            HandleSignal(from, message);
        }
        else {
            LOG(LOG_VERBOSE, "[TanHost] unknown signaling Type=", type);
        }
    }

    void HandleTurnConfig(const std::string& json_text) {
        Json::Value turn;
        if (!ParseJson(json_text, turn) || !turn.isObject()) {
            LOG(LOG_WARN, "[TanHost] TURN config is not valid JSON");
            return;
        }
        std::vector<std::string> servers;
        if (turn["TurnAuthServers"].isArray()) {
            for (const auto& srv : turn["TurnAuthServers"]) {
                const std::string user = srv["Username"].isString() ? srv["Username"].asString() : "";
                const std::string pass = srv["Password"].isString() ? srv["Password"].asString() : "";
                if (!srv["Urls"].isArray()) continue;
                for (const auto& u : srv["Urls"]) {
                    if (!u.isString()) continue;
                    const std::string url = u.asString();
                    if (url.rfind("turn:", 0) == 0) {
                        servers.push_back("turn:" + UrlEncode(user) + ":" + UrlEncode(pass)
                                          + "@" + url.substr(5));
                    }
                    else {
                        servers.push_back(url);
                    }
                }
            }
        }
        // 凭据会过期：按服务端给的 ExpirationInSeconds 提前 5 分钟再要一份
        //（最少 60s，与 TanGame 的刷新策略一致）。
        int refresh_sec = 300;
        if (turn["ExpirationInSeconds"].isInt() || turn["ExpirationInSeconds"].isUInt()) {
            const int exp = (int)turn["ExpirationInSeconds"].asInt64();
            refresh_sec = exp - 300;
            if (refresh_sec < 60) refresh_sec = 60;
        }
        size_t count = 0;
        {
            std::lock_guard<std::mutex> lk(m_ice_mutex);
            m_ice_servers.swap(servers);
            m_have_turn = true;
            count = m_ice_servers.size();
        }
        m_turn_refresh_sec.store(refresh_sec, std::memory_order_release);
        m_turn_cv.notify_all();
        LOG(LOG_VERBOSE, "[TanHost] TURN config received, ice_servers=", count,
            " refresh=", refresh_sec, "s");
    }

    void HandleSignal(const std::string& from, const std::string& message) {
        const auto first = message.find(' ');
        if (first == std::string::npos) return;
        const auto second = message.find(' ', first + 1);
        if (second == std::string::npos) return;
        const std::string cmd = message.substr(0, first);
        const std::string conn = message.substr(first + 1, second - first - 1);
        const std::string data = message.substr(second + 1);
        const std::string key = from + "|" + conn;

        if (cmd == "CONNECTREQUEST") {
            LOG(LOG_VERBOSE, "[TanHost] CONNECTREQUEST from ", from, " conn=", conn);
            WriteHostStatus("guest-connect", "from=" + from + " conn=" + conn);
            CreatePeer(from, conn, data);
        }
        else if (cmd == "CANDIDATEADD") {
            std::shared_ptr<HostGuest> st;
            {
                std::lock_guard<std::mutex> lk(m_guests_mutex);
                auto it = m_guests.find(key);
                if (it != m_guests.end()) st = it->second;
            }
            if (!st) {
                // 竞态兜底：CONNECTREQUEST 与 CANDIDATEADD 都经同一条 WS，按序到达，
                // 正常不会走到这里；缓存后在建 PC 时补上。
                std::lock_guard<std::mutex> lk(m_guests_mutex);
                m_pending_candidates[key].push_back(data);
                return;
            }
            try {
                st->pc->addRemoteCandidate(rtc::Candidate(data, "0"));
            }
            catch (const std::exception& e) {
                LOG(LOG_WARN, "[TanHost] addRemoteCandidate failed: ", e.what());
            }
        }
        else if (cmd == "CONNECTERROR") {
            LOG(LOG_WARN, "[TanHost] CONNECTERROR from ", from, " code=", data);
        }
        else {
            LOG(LOG_VERBOSE, "[TanHost] unknown signal cmd: ", cmd);
        }
    }

    void CreatePeer(const std::string& from, const std::string& conn, const std::string& sdp) {
        // 同一个 (from, conn) 重复发起（客户端重试）时，先回收旧 PC。
        {
            std::shared_ptr<HostGuest> old;
            {
                std::lock_guard<std::mutex> lk(m_guests_mutex);
                auto it = m_guests.find(from + "|" + conn);
                if (it != m_guests.end()) {
                    old = it->second;
                    m_guests.erase(it);
                    m_guests_dirty.store(true, std::memory_order_release);
                }
            }
            if (old && old->pc) {
                try { old->pc->close(); } catch (...) {}
            }
        }

        // TURN 凭据通常在 WS 连上后立刻到；稍等一下，避免第一台 PC 没有 ICE 服务器。
        std::vector<std::string> ice;
        {
            std::unique_lock<std::mutex> lk(m_ice_mutex);
            m_turn_cv.wait_for(lk, std::chrono::milliseconds(800), [this] {
                return m_have_turn || !m_running.load(std::memory_order_acquire);
            });
            ice = m_ice_servers;
        }
        if (!m_running.load(std::memory_order_acquire)) return;

        auto st = std::make_shared<HostGuest>();
        st->from = from;
        st->conn_id = conn;

        rtc::Configuration config;
        for (const auto& url : ice) {
            config.iceServers.emplace_back(url);
        }

        std::shared_ptr<rtc::PeerConnection> pc;
        try {
            pc = std::make_shared<rtc::PeerConnection>(config);
        }
        catch (const std::exception& e) {
            LOG(LOG_ERROR, "[TanHost] create PeerConnection failed: ", e.what());
            return;
        }
        st->pc = pc;

        std::weak_ptr<HostServerImpl> weak_self = shared_from_this();
        std::weak_ptr<HostGuest> weak_st = st;

        // 注：桥接的目标会话不在建连阶段创建 —— 它需要客人的 Login 链解析出显示名，
        // 且必须等客人真正登录时才发起（见 OnGuestLogin -> StartTargetSession）。

        pc->onLocalDescription([weak_self, weak_st](rtc::Description desc) {
            auto self = weak_self.lock();
            auto st = weak_st.lock();
            if (!self || !st) return;
            if (desc.type() != rtc::Description::Type::Answer) {
                LOG(LOG_VERBOSE, "[TanHost] local description type=",
                    static_cast<int>(desc.type()), " (not answer), ignored");
                return;
            }
            std::string sdp = static_cast<std::string>(desc);
            static const std::regex o_line_re(R"(\no=(\S+) (\d+) \d+ )");
            sdp = std::regex_replace(sdp, o_line_re, "\no=$1 $2 2 ");
            self->SendType1(st->from, "CONNECTRESPONSE " + st->conn_id + " " + sdp);
        });

        pc->onLocalCandidate([weak_self, weak_st](rtc::Candidate cand) {
            auto self = weak_self.lock();
            auto st = weak_st.lock();
            if (!self || !st) return;
            self->SendType1(st->from,
                "CANDIDATEADD " + st->conn_id + " " + static_cast<std::string>(cand));
        });

        pc->onStateChange([weak_self, weak_st, key = from + "|" + conn]
        (rtc::PeerConnection::State state) {
            auto st = weak_st.lock();
            if (!st) return;
            LOG(LOG_VERBOSE, "[TanHost] guest ", st->from, " conn ", st->conn_id,
                " state=", static_cast<int>(state));
            if (state == rtc::PeerConnection::State::Failed ||
                state == rtc::PeerConnection::State::Disconnected ||
                state == rtc::PeerConnection::State::Closed) {
                auto self = weak_self.lock();
                if (!self) return;
                std::lock_guard<std::mutex> lk(self->m_guests_mutex);
                auto it = self->m_guests.find(key);
                if (it != self->m_guests.end() && it->second == st) {
                    self->m_guests.erase(it);
                    self->m_guests_dirty.store(true, std::memory_order_release);
                }
            }
        });

        pc->onDataChannel([weak_self, weak_st](std::shared_ptr<rtc::DataChannel> dc) {
            auto self = weak_self.lock();
            auto st = weak_st.lock();
            if (!self || !st || !dc) return;
            const std::string label = dc->label();
            LOG(LOG_VERBOSE, "[TanHost] data channel '", label, "' from ", st->from);
            if (label == "ReliableDataChannel") {
                {
                    std::lock_guard<std::mutex> lk(st->mu);
                    st->reliable = dc;
                }
                dc->onOpen([weak_self, weak_st]() {
                    auto self = weak_self.lock();
                    auto st = weak_st.lock();
                    if (!self || !st) return;
                    {
                        std::lock_guard<std::mutex> lk(st->mu);
                        st->reliable_open = true;
                    }
                    WriteHostStatus("mc-dc-open", "from=" + st->from);
                });
                dc->onMessage([weak_self, weak_st](rtc::message_variant msg) {
                    auto self = weak_self.lock();
                    auto st = weak_st.lock();
                    if (!self || !st) return;
                    self->OnGuestMessage(st, msg);
                });
                dc->onClosed([weak_st]() {
                    auto st = weak_st.lock();
                    if (!st) return;
                    {
                        std::lock_guard<std::mutex> lk(st->mu);
                        st->reliable_open = false;
                        st->reliable_closed = true;
                    }
                    // 客人通道已关：目标会话立刻停止拉包/转发，避免继续对已关通道刷
                    // dc->send 失败日志，也避免把已离线的客人算进流量统计。
                    if (st->target) st->target->RequestStop();
                    LOG(LOG_VERBOSE, "[TanHost] ReliableDataChannel closed from ", st->from);
                });
                dc->onError([weak_st](std::string err) {
                    auto st = weak_st.lock();
                    if (!st) return;
                    LOG(LOG_WARN, "[TanHost] DataChannel error: ", err);
                });
            }
            else if (label == "UnreliableDataChannel") {
                {
                    std::lock_guard<std::mutex> lk(st->mu);
                    st->unreliable = dc;   // 强引用，绝不能让它析构（见 HostGuest 注释）
                }
                dc->onOpen([]() {});
                dc->onMessage([](rtc::message_variant) {
                    // 本工程只用可靠通道承载 MC 协议。
                });
                dc->onClosed([weak_st]() {
                    auto st = weak_st.lock();
                    if (!st) return;
                    LOG(LOG_VERBOSE, "[TanHost] UnreliableDataChannel closed from ", st->from);
                });
                dc->onError([weak_st](std::string err) {
                    auto st = weak_st.lock();
                    if (!st) return;
                    LOG(LOG_WARN, "[TanHost] UnreliableDataChannel error: ", err);
                });
            }
        });

        {
            std::lock_guard<std::mutex> lk(m_guests_mutex);
            m_guests[from + "|" + conn] = st;
            m_guests_dirty.store(true, std::memory_order_release);
        }

        // 先前缓存过的候选在这里补上。
        std::vector<std::string> pending;
        {
            std::lock_guard<std::mutex> lk(m_guests_mutex);
            auto it = m_pending_candidates.find(from + "|" + conn);
            if (it != m_pending_candidates.end()) {
                pending.swap(it->second);
                m_pending_candidates.erase(it);
            }
        }

        try {
            pc->setRemoteDescription(rtc::Description(sdp, "offer"));
            for (const auto& c : pending) {
                pc->addRemoteCandidate(rtc::Candidate(c, "0"));
            }
        }
        catch (const std::exception& e) {
            LOG(LOG_ERROR, "[TanHost] setRemoteDescription failed: ", e.what());
            std::lock_guard<std::mutex> lk(m_guests_mutex);
            m_guests.erase(from + "|" + conn);
            m_guests_dirty.store(true, std::memory_order_release);
            try { pc->close(); } catch (...) {}
        }
    }

    // NetherNet 成帧：首字节 = 剩余段数（递减到 0 表示消息完整）。
    void OnGuestMessage(const std::shared_ptr<HostGuest>& st, const rtc::message_variant& msg) {
        std::vector<uint8_t> frame;
        if (auto* bin = std::get_if<rtc::binary>(&msg)) {
            frame.assign(reinterpret_cast<const uint8_t*>(bin->data()),
                         reinterpret_cast<const uint8_t*>(bin->data()) + bin->size());
        }
        else if (auto* str = std::get_if<std::string>(&msg)) {
            frame.assign(str->begin(), str->end());
        }
        if (frame.size() < 2) return;
        LOG(LOG_VERBOSE, "[TanHost] dc frame bytes=", frame.size(),
            " counter=", (int)frame[0], " head=", HexPrefix(frame, 8));

        std::vector<uint8_t> complete;
        {
            std::lock_guard<std::mutex> lk(st->mu);
            const uint8_t remaining = frame[0];
            if (st->recv_expected >= 0 &&
                remaining != static_cast<uint8_t>(st->recv_expected)) {
                LOG(LOG_WARN, "[TanHost] out-of-order segment: expected ", st->recv_expected,
                    ", got ", (int)remaining, " - dropping");
                st->recv_buf.clear();
                st->recv_expected = -1;
                return;
            }
            st->recv_buf.insert(st->recv_buf.end(), frame.begin() + 1, frame.end());
            if (remaining > 0) {
                st->recv_expected = (int)remaining - 1;
                return;
            }
            complete.swap(st->recv_buf);
            st->recv_expected = -1;
        }

        // 收包管线与客户端发送侧严格对称：解密 -> 去 8 字节签名并校验 -> 解压。
        // 加解密是跨消息连续的密钥流，必须整条消息处理一次（不能按 NetherNet 分段）。
        std::vector<uint8_t> payload;
        {
            std::lock_guard<std::mutex> lk(st->mu);
            if (st->secure) {
                if (!st->recv_cipher || st->session_key.empty()) {
                    LOG(LOG_ERROR, "[TanHost] 会话已加密但接收密钥缺失，丢弃消息");
                    return;
                }
                if (!st->recv_cipher->decrypt(complete)) {
                    LOG(LOG_WARN, "[TanHost] 解密 MC 消息失败，bytes=", complete.size());
                    return;
                }
                if (complete.size() < 8) {
                    LOG(LOG_WARN, "[TanHost] 解密后消息不足 8 字节签名，bytes=", complete.size());
                    return;
                }
                uint8_t got[8];
                std::memcpy(got, complete.data() + complete.size() - 8, 8);
                complete.resize(complete.size() - 8);
                uint8_t want[8];
                if (!ComputeGcmSign(complete, st->session_key, st->recv_num, want) ||
                    std::memcmp(got, want, 8) != 0) {
                    LOG(LOG_WARN, "[TanHost] 入向 GCM 校验失败 counter=", st->recv_num,
                        " bytes=", complete.size());
                    return;
                }
                st->recv_num++;
            }
            if (st->compression_enabled && st->decomp) {
                if (!st->decomp->DecompressInto(complete, payload)) {
                    LOG(LOG_WARN, "[TanHost] 解压 MC 包失败，bytes=", complete.size(),
                        " head=", HexPrefix(complete, 8));
                    return;
                }
            }
            else {
                payload.swap(complete);
            }
        }
        HandleMcMessage(st, payload);
    }

    void HandleMcMessage(const std::shared_ptr<HostGuest>& st, const std::vector<uint8_t>& msg) {
        // 桥接模式：登录阶段由本地会话处理、玩法包转给目标会话；普通模式保持原逻辑。
        if (BridgeEnabled()) {
            HandleMcMessageBridge(st, msg);
            return;
        }
        size_t pos = 0;
        while (pos < msg.size()) {
            const size_t len_pos = pos;
            uint32_t len = 0;
            if (!ReadVarUInt(msg, pos, &len)) break;
            if (len == 0 || pos + len > msg.size()) {
                LOG(LOG_WARN, "[TanHost] bad MC packet length at ", len_pos,
                    " len=", len, " total=", msg.size(),
                    " head=", HexPrefix(msg, 8));
                break;
            }
            const size_t body_end = pos + len;
            size_t body_pos = pos;
            uint32_t id = 0;
            if (!ReadVarUInt(msg, body_pos, &id)) {
                pos = body_end;
                continue;
            }
            const size_t payload_size = body_end - body_pos;
            // 只把插件订阅的包投给插件宿主；未订阅时这里只是一次原子判断。
            m_api.OnPacket(st->from, PlayerIdOf(st->from), id,
                           msg.data() + body_pos, payload_size);
            switch (id) {
            case 193: {  // RequestNetworkSettings（payload 首 4 字节 = 客户端协议号，BE）
                int client_proto = -1;
                if (payload_size >= 4 && body_pos + 4 <= msg.size()) {
                    const uint8_t* p = msg.data() + body_pos;
                    client_proto = (int)(((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
                                         ((uint32_t)p[2] << 8) | (uint32_t)p[3]);
                }
                LOG(LOG_VERBOSE, "[TanHost] guest ", st->from,
                    " -> RequestNetworkSettings protocol=", client_proto);
                // 客户端在进房前就会按房间 RoomTips.GameVersion 做版本比较；这里再把
                // 它实际的协议号打出来，方便把建房版本改成与客户端一致。
                const std::string want =
                    client_proto == 860 ? "1.21.120.0" :
                    client_proto == 898 ? "1.21.130.0" : std::string();
                if (!want.empty() && m_cfg.game_version != want) {
                    LOG(LOG_WARN, "[TanHost] 房主版本 ", m_cfg.game_version,
                        " 与客户端协议 ", client_proto, " 不一致；请把「建房版本」改为 ",
                        want, " 后重建房间");
                }
                SendNetworkSettings(st);
                break;
            }
            case 1:     // Login
                // Login 包体里带着客户端的登录链，链首 JWT 的 x5u 就是它的 ECDH 公钥。
                OnGuestLogin(st, msg, body_pos, body_end);
                break;
            case 4:     // ClientToServerHandshake（空包体，握手完成的确认）
                LOG(LOG_VERBOSE, "[TanHost] guest ", st->from, " -> ClientToServerHandshake");
                OnHandshakeDone(st);
                break;
            case 9: {   // Text（玩家聊天）：转给插件的 on_text
                std::vector<uint8_t> body(
                    msg.begin() + (std::ptrdiff_t)body_pos,
                    msg.begin() + (std::ptrdiff_t)body_end);
                Text text;
                text.Deserializ(body);
                m_api.OnText(st->from, PlayerIdOf(st->from), text._data, text._data2);
                break;
            }
            case 129:   // ClientCacheStatus
                break;
            case 8: {   // ResourcePackClientResponse（首字节 = 状态）
                uint8_t status = (payload_size > 0) ? msg[body_pos] : 0;
                LOG(LOG_VERBOSE, "[TanHost] guest ", st->from,
                    " -> ResourcePackClientResponse status=", (int)status);
                OnPackResponse(st, status);
                break;
            }
            case 69: {  // RequestChunkRadius：参考实现在这里回 ChunkRadiusUpdated + PlayStatus(PlayerSpawn)
                size_t rp = body_pos;
                uint32_t radius = 12;
                ReadVarUInt(msg, rp, &radius);
                LOG(LOG_VERBOSE, "[TanHost] guest ", st->from, " -> RequestChunkRadius ", radius);
                {
                    std::lock_guard<std::mutex> lk(st->mu);
                    if (st->transfer_sent || st->chunk_radius_answered) break;
                }
                std::vector<uint8_t> out;
                AppendVarUInt(out, radius ? radius : 12);
                // ⚠ 必须「发送成功才置位」。原来先置 chunk_radius_answered = true
                // 再发包；若此刻 reliable 尚未登记 / 已关闭，
                // SendPayloadPacket 返回 false 但标志已置位 —— 客户端永远等不到
                // ChunkRadiusUpdated，只能卡到超时；且后续重试也被这个标志挡住。
                const bool sent = SendPayloadPacket(st, 70, out, true);
                {
                    std::lock_guard<std::mutex> lk(st->mu);
                    st->chunk_radius_answered = sent;
                }
                // PlayStatus(PlayerSpawn=3) 必须在客户端发 id=113 **之前**下发：
                // 客户端（含本工程客户端）只有收到 3 + ChunkRadiusUpdated 才会发
                // SetLocalPlayerAsInitialised。此前把它放在 id=113 的回包里，双方死等。
                SendPlayStatus(st, 3);
                if (m_auto_transfer.load(std::memory_order_acquire)) {
                    TransferOne(st);   // 开关打开：玩家进世界后立即自动转服
                }
                break;
            }
            case 113:   // SetLocalPlayerAsInitialised
                OnGuestInitialised(st);
                break;
            default:
                LOG(LOG_VERBOSE, "[TanHost] guest ", st->from, " -> packet id=", id,
                    " size=", payload_size);
                break;
            }
            // 主动转服：已在世界里的玩家，只要再发出任意数据包就下发 Transfer。
            MaybeAutoTransfer(st);
            pos = body_end;
        }
    }

    // 目标就绪且未被手动断开时才转发客人数据。
    bool ForwardOpen(const std::shared_ptr<HostGuest>& st) {
        return st->target && !st->target_detached.load(std::memory_order_acquire)
            && st->target->Ready();
    }

    // 桥接模式的客人消息分发：
    //   · 193/1/4/8 是登录阶段包，由本地最小会话处理（客人不可能自己完成加密握手）；
    //   · 其余玩法包在目标会话拿到 StartGame 后原样转发（字节不改）。
    void HandleMcMessageBridge(const std::shared_ptr<HostGuest>& st,
                               const std::vector<uint8_t>& msg) {
        // 把这一条客人消息里的玩法包合并成一条目标消息：减少入队次数与 RakNet 发送次数，
        // 包顺序保持不变（登录阶段包仍按原顺序本地处理）。
        std::vector<uint8_t> out_batch;
        out_batch.reserve(msg.size());
        size_t pos = 0;
        while (pos < msg.size()) {
            const size_t len_pos = pos;
            uint32_t len = 0;
            if (!ReadVarUInt(msg, pos, &len)) break;
            if (len == 0 || pos + len > msg.size()) {
                LOG(LOG_WARN, "[TanHost] 桥接[", st->from, "] 包长度非法 at ", len_pos,
                    " len=", len, " total=", msg.size());
                break;
            }
            const size_t body_start = pos;
            const size_t body_end = pos + len;
            size_t body_pos = body_start;
            uint32_t id = 0;
            if (!ReadVarUInt(msg, body_pos, &id)) { pos = body_end; continue; }
            const size_t payload_size = body_end - body_pos;
            m_api.OnPacket(st->from, PlayerIdOf(st->from), id,
                           msg.data() + body_pos, payload_size);
            switch (id) {
            case 193: {  // RequestNetworkSettings：本地会话的压缩协商
                int client_proto = -1;
                if (payload_size >= 4) {
                    const uint8_t* p = msg.data() + body_pos;
                    client_proto = (int)(((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
                                         ((uint32_t)p[2] << 8) | (uint32_t)p[3]);
                }
                LOG(LOG_INFO, "[TanHost] 桥接[", st->from,
                    "] 客人 RequestNetworkSettings protocol=", client_proto);
                if (client_proto > 0) st->client_protocol = (uint32_t)client_proto;
                SendNetworkSettings(st);
                // 协议已确定：提前建立目标会话（与客人的资源包流程并行），
                // 真实 StartGame 一到就立即下发给客户端，让玩家直接进入真实世界。
                if (!st->target) {
                    LOG(LOG_INFO, "[TanHost] 桥接[", st->from, "] 预连接目标服务器 ",
                        m_cfg.bridge_host, ":", m_cfg.bridge_port,
                        "（客人协议=", st->client_protocol, "）");
                    AttachTargetSession(st, m_cfg.bridge_host, m_cfg.bridge_port);
                }
                break;
            }
            case 1:     // Login：本地回 PlayStatus + 资源包信息，并启动目标登录
                OnGuestLogin(st, msg, body_pos, body_end);
                break;
            case 4:     // ClientToServerHandshake：本地明文模式不需要
                LOG(LOG_VERBOSE, "[TanHost] 桥接[", st->from,
                    "] 客人 ClientToServerHandshake（本地会话无需握手）");
                break;
            case 8: {   // ResourcePackClientResponse：本地资源包流程
                uint8_t status = (payload_size > 0) ? msg[body_pos] : 0;
                LOG(LOG_VERBOSE, "[TanHost] 桥接[", st->from,
                    "] 客人 ResourcePackClientResponse status=", (int)status);
                OnPackResponse(st, status);
                break;
            }
            case 113:   // SetLocalPlayerAsInitialised：玩家已进入世界 -> 等待从这里开始计时
                OnGuestInitialised(st);
                if (st->target) st->target->NotifyPlayerEnteredWorld();
                if (ForwardOpen(st)) {
                    AppendVarUInt(out_batch, len);
                    out_batch.insert(out_batch.end(),
                                     msg.begin() + (std::ptrdiff_t)body_start,
                                     msg.begin() + (std::ptrdiff_t)body_end);
                }
                break;
            default:
                if (ForwardOpen(st)) {
                    // Animate 的兼容性由 Geyser 扩展的 v898_netease 序列化器处理，桥不改写。
                    AppendVarUInt(out_batch, len);
                    out_batch.insert(out_batch.end(),
                                     msg.begin() + (std::ptrdiff_t)body_start,
                                     msg.begin() + (std::ptrdiff_t)body_end);
                }
                else {
                    LOG(LOG_VERBOSE, "[TanHost] 桥接[", st->from,
                        "] 目标尚未就绪，暂不转发包 id=", id);
                }
                break;
            }
            pos = body_end;
        }
        if (!out_batch.empty() && st->target) {
            st->target->SendToServer(std::move(out_batch));
        }
    }

    void SendNetworkSettings(const std::shared_ptr<HostGuest>& st) {
        BinaryWriter bw(16);
        // 与网易服务端/官方本地联机一致：threshold=1、algorithm=2（NetEase 持久 deflate）。
        // 客户端收到后会用同一算法压缩它的后续包（Login 等）。
        bw.WriteUInt16(1);         // CompressionThreshold
        bw.WriteUInt16(2);         // CompressionAlgorithm = NetEase persistent deflate
        bw.WriteBool(false);       // ClientThrottle
        bw.WriteUInt8(0);          // ClientThrottleThreshold
        bw.WriteFloat(0.0f);       // ClientThrottleScalar
        const std::vector<uint8_t> msg = McMessage(McContent(143, bw.vect()));
        LOG(LOG_VERBOSE, "[TanHost] -> NetworkSettings (id=143, threshold=1, algo=2) bytes=", msg.size());

        // 先建好双向压缩流并置位，再以**明文**发 NetworkSettings：
        // 客户端只会在收到它之后才开始压缩，这里提前置位可避免「Login 先到、标志后置」的竞态。
        try {
            std::lock_guard<std::mutex> lk(st->mu);
            if (!st->comp) st->comp = std::make_unique<ZlibStreamCompressor>();
            if (!st->decomp) st->decomp = std::make_unique<ZlibStreamCompressor>();
            st->compression_enabled = true;
        }
        catch (const std::exception& e) {
            LOG(LOG_ERROR, "[TanHost] init compression failed: ", e.what());
            return;
        }
        if (!SendMc(st, msg, /*allow_compress=*/false)) {
            LOG(LOG_WARN, "[TanHost] NetworkSettings 发送失败（可靠通道未就绪）");
        }
    }

    // 发送一个「id + payload」形式的 MC 包；payload 已经是包体（不含 id/长度）。
    // ⚠ 返回 bool：调用方需要「发送成功才置状态位」。
    // 原来返 void，于是 chunk_radius_answered / pack_stack_sent / spawn_sent 只能
    //  在发送**之前**置位 —— 一旦 SendMc 失败（reliable 未登记 / 已关闭），
    // 客户端永远等不到该包，且标志位阻止了重试。
    bool SendPayloadPacket(const std::shared_ptr<HostGuest>& st, uint32_t id,
                           const std::vector<uint8_t>& payload, bool allow_compress = true) {
        return SendMc(st, McMessage(McContent(id, payload)), allow_compress);
    }

    bool SendPayloadPacket(const std::shared_ptr<HostGuest>& st, uint32_t id,
                           const uint8_t* data, size_t size, bool allow_compress = true) {
        return SendPayloadPacket(st, id, std::vector<uint8_t>(data, data + size), allow_compress);
    }

    bool SendPlayStatus(const std::shared_ptr<HostGuest>& st, uint32_t status) {
        BinaryWriter bw(8);
        bw.WriteUInt32_Big(status);
        return SendMc(st, McMessage(McContent(2, bw.vect())));
    }

    // 桥接登录需要一份皮肤数据（与正常客户端同源：工作目录的 skin_data.json）。
    // 只读一次；缺失时仍继续（Geyser 可能拒绝空皮肤，日志会明确提示）。
    std::string LoadBridgeSkinData() {
        static const std::string skin = [] {
            std::string data = ReadTextFile("skin_data.json");
            if (data.empty()) {
                LOG(LOG_WARN, "[TanHost] 未找到 skin_data.json，桥接登录将使用空皮肤");
            }
            return data;
        }();
        return skin;
    }

    // 为目标服务器建一条新会话（host/port 由调用方决定）。
    void AttachTargetSession(const std::shared_ptr<HostGuest>& st,
                             const std::string& host, int port) {
        const uint32_t proto = st->client_protocol
            ? st->client_protocol : MinecraftBedrockProtocolVersion;
        std::weak_ptr<HostServerImpl> weak_self = shared_from_this();
        std::weak_ptr<HostGuest> weak_st = st;
        st->target = std::make_shared<BridgeTargetSession>(
            host, port, std::string(), std::string(),
            st->from, proto,
            [weak_self, weak_st](std::vector<uint8_t>&& message) {
                auto self = weak_self.lock();
                auto guest = weak_st.lock();
                if (!self || !guest) return false;
                // 客人侧是房间明文会话：用本地 algo=2 压缩流写回，不加密。
                return self->SendMc(guest, std::move(message));
            });
        // 进入节奏：StartGame 立即下发；之后的数据包按模式延迟/挂起。
        st->target->SetPostStartHold(m_manual_forward.load(std::memory_order_acquire));
        st->target->SetPostStartDelay(
            (int64_t)m_forward_delay_seconds.load(std::memory_order_acquire) * 1000);
        st->target->Start();
    }

    // 目标服务器登录身份：客人 Login 解析出显示名/皮肤后补上（预连接链路可能已有内
    // 容）；若目标会话还不存在则现在建立。
    // ⚠ 目标登录必须用客人实际协议号：客人发来的包是按它编码的，目标若用别的版本
    //   序列化（例如 Animate 的 action/data 字段不同），转发过去就会被判 MALFORMED_PACKET。
    void StartTargetSession(const std::shared_ptr<HostGuest>& st) {
        if (!st->target) {
            LOG(LOG_INFO, "[TanHost] 桥接[", st->from, "] 建立目标服务器会话 ",
                m_cfg.bridge_host, ":", m_cfg.bridge_port,
                "（客人协议=", st->client_protocol, "）");
            AttachTargetSession(st, m_cfg.bridge_host, m_cfg.bridge_port);
        }
        if (!st->target) return;
        // 优先用客人自己的客户端数据（平台/型号/语言与客人一致）；解析失败才回退本机文件。
        const std::string skin = st->client_skin_json.empty()
            ? LoadBridgeSkinData() : st->client_skin_json;
        st->target_detached.store(false, std::memory_order_release);
        st->target->SetLoginInfo(st->player_name, skin);
    }

    void OnGuestLogin(const std::shared_ptr<HostGuest>& st, const std::vector<uint8_t>& msg,
                      size_t body_pos, size_t body_end) {
        {
            std::lock_guard<std::mutex> lk(st->mu);
            if (st->login_handled) return;
            st->login_handled = true;
        }

        // 桥接模式：网易客户端在房间模式下不回应 ServerToClientHandshake，
        // 所以客人侧只做明文登录；目标服务器的加密登录由 BridgeTargetSession 终结。
        if (BridgeEnabled()) {
            // 先回 PlayStatus + 资源包信息：客人不必等 clientData 解析/目标登录链生成。
            // 目标链路通常在 193 阶段已经预连接，这里的解析只影响目标 Login 的发出时间。
            OnHandshakeDone(st);
            std::string chain_json;
            std::string skin_jwt;
            if (ParseLoginChain(msg, body_pos, body_end, &chain_json, &skin_jwt)) {
                st->player_name = ExtractClientDisplayName(chain_json);
                st->client_skin_json = ExtractSkinDataJson(skin_jwt);
            }
            if (!st->client_skin_json.empty()) {
                Json::Value client;
                if (ParseJsonText(st->client_skin_json, &client)) {
                    // 网易客户端上报的 GameVersion 是自家版本区间（如 "26.1-26.1.2"），
                    // 而 Geyser 展示的是官方 Bedrock 版本号。按协议映射成官方版本，
                    // 与 Geyser 自己 getBedrockCodec(protocol).getMinecraftVersion() 一致。
                    auto officialVersion = [](uint32_t proto) -> const char* {
                        switch (proto) {
                        case 898: return "1.21.130";   // Geyser v898 codec: 1.21.130 / 131 / 132
                        default:  return nullptr;
                        }
                    };
                    const char* official = officialVersion(st->client_protocol);
                    const std::string ver = client["GameVersion"].asString();
                    bool changed = false;
                    if (official) {
                        client["GameVersion"] = official;
                        changed = true;
                    } else {
                        // 未知协议：至少去掉网易的 "-" 区间，显示单个版本号。
                        const size_t dash = ver.find('-');
                        if (dash != std::string::npos) {
                            client["GameVersion"] = ver.substr(0, dash);
                            changed = true;
                        }
                    }
                    if (changed) {
                        Json::FastWriter fw;
                        std::string rewritten = fw.write(client);
                        if (!rewritten.empty() && rewritten.back() == '\n') rewritten.pop_back();
                        st->client_skin_json = std::move(rewritten);
                    }
                    LOG(LOG_INFO, "[TanHost] 桥接[", st->from, "] 客人客户端数据: DeviceOS=",
                        client["DeviceOS"].asInt(), "，DeviceModel=",
                        client["DeviceModel"].asString(), "，GameVersion=",
                        client["GameVersion"].asString());
                }
            } else {
                LOG(LOG_WARN, "[TanHost] 桥接[", st->from,
                    "] 未能解析客人 clientData，目标登录将回退本机 skin_data.json");
            }
            if (st->player_name.empty()) {
                st->player_name = "Player_" + st->from.substr(0, 8);
            }
            StartTargetSession(st);   // 预连接通常已建好；这里补上登录身份
            return;
        }

        // 网易 NetherNet 本地联机（房间）模式下，客户端只等 PlayStatus，不要求加密握手
        // （参考实现 pre-transfer-server 在 PhoenixBuilder/网易分支里同样跳过了握手）。
        // 需要恢复标准 BDS 流程时把这里改成 true。
        if (!kUseEncryptionHandshake) {
            LOG(LOG_VERBOSE, "[TanHost] 跳过加密握手，直接下发 PlayStatus（房间明文模式）");
            OnHandshakeDone(st);
            return;
        }

        // 官方流程：Login -> ServerToClientHandshake -> （客户端回 id=4）-> PlayStatus。
        // 客户端只会在握手成功后接受后续的明文/未加密数据，因此握手失败时退回旧路径
        // （仍发 PlayStatus + ResourcePacksInfo），便于从日志判断是哪一环没成。
        std::string chain_json;
        std::string client_pub;
        if (ParseLoginChain(msg, body_pos, body_end, &chain_json)) {
            client_pub = ExtractClientPublicKey(chain_json);
        }
        if (!client_pub.empty()) {
            std::string err;
            if (PrepareHandshakeKeys(st.get(), client_pub, &err)) {
                if (SendServerToClientHandshake(st)) {
                    LOG(LOG_VERBOSE, "[TanHost] -> ServerToClientHandshake (P-384 ECDH), waiting id=4");
                    return;
                }
                LOG(LOG_ERROR, "[TanHost] 握手包发送失败");
            }
            else {
                LOG(LOG_ERROR, "[TanHost] 握手密钥协商失败：", err);
            }
        }
        else {
            LOG(LOG_WARN, "[TanHost] Login 中未找到客户端公钥（chain/Certificate -> x5u）");
        }
        OnHandshakeDone(st);
    }

    // 握手完成（收到 ClientToServerHandshake）后进入登录成功阶段。
    void OnHandshakeDone(const std::shared_ptr<HostGuest>& st) {
        {
            std::lock_guard<std::mutex> lk(st->mu);
            if (st->play_status_sent) return;
            st->play_status_sent = true;
        }
        SendPlayStatus(st, 0);   // LoginSuccess

        // 进服流程：PlayStatus -> ResourcePacksInfo -> ResourcePackStack -> StartGame。
        // 转服只由启动器「主动转服」触发，不在此处自动下发。
        static const std::vector<uint8_t> kResourcePacksInfoBuilt = BuildResourcePacksInfoPacket();
        SendPayloadPacket(st, 6, kResourcePacksInfoBuilt);
        HostPrint("玩家登录成功：" + st->from);
    }

    // 发送 ServerToClientHandshake（压缩、不加密），成功后把会话切到加密态。
    // 必须在 send_mu 内完成「发包 + 置位」：否则并发的下一条消息可能抢在置位前
    // 以明文发出，客户端的解密流立即错位。
    bool SendServerToClientHandshake(const std::shared_ptr<HostGuest>& st) {
        const std::string jwt = BuildHandshakeJwt(*st);
        if (jwt.empty()) {
            LOG(LOG_ERROR, "[TanHost] 握手 JWT 生成失败");
            return false;
        }
        std::vector<uint8_t> payload;
        AppendVarUInt(payload, (uint32_t)jwt.size());   // String：varint 长度 + UTF-8
        payload.insert(payload.end(), jwt.begin(), jwt.end());
        const std::vector<uint8_t> message = McMessage(McContent(3, payload));

        std::lock_guard<std::mutex> send_lock(st->send_mu);
        if (!SendMcLocked(st, message, /*allow_compress=*/true, /*encrypt=*/false)) {
            return false;
        }
        {
            std::lock_guard<std::mutex> lk(st->mu);
            st->secure = true;
        }
        LOG(LOG_VERBOSE, "[TanHost] -> ServerToClientHandshake bytes=", message.size(),
            " (compressed, plaintext)");
        return true;
    }

    // 参考实现的资源包阶段节奏：
    //   HaveAllPacks(3) -> ResourcePackStack
    //   Completed(4)    -> StartGame（随后客户端发 RequestChunkRadius，再进入出生流程）
    // ⚠ 不能把 StartGame + AddPlayer 一起塞过去：抓包里的 AddPlayer 来自另一局会话，
    //   其 runtime id 与 StartGame 的 player runtime id 不一致，客户端会直接断开。
    void OnPackResponse(const std::shared_ptr<HostGuest>& st, uint8_t status) {
        if (status != 3 && status != 4) return;   // 1=Refused / 2=SendPacks 不处理

        bool need_stack = false;
        {
            std::lock_guard<std::mutex> lk(st->mu);
            if (st->transfer_sent) return;
            if (!st->pack_stack_sent) need_stack = true;
        }
        bool stack_ok = true;
        if (need_stack) {
            static const std::vector<uint8_t> kResourcePackStackBuilt = BuildResourcePackStackPacket();
            // ⚠ 「发送成功才置位」：原来先在锁内置 pack_stack_sent = true
            // 再发包，一旦发送失败客户端再也拿不到 ResourcePackStack。
            stack_ok = SendPayloadPacket(st, 7, kResourcePackStackBuilt);
            if (stack_ok) {
                std::lock_guard<std::mutex> lk(st->mu);
                st->pack_stack_sent = true;
            }
            LOG(LOG_VERBOSE, "[TanHost] -> ResourcePackStack", stack_ok ? "" : " (send failed)");
        }
        if (status != 4) return;   // 等 Completed 再给 StartGame

        // 桥接模式：不下发本地假世界，等上游 StartGame 后转发。
        if (BridgeEnabled()) return;

        {
            std::lock_guard<std::mutex> lk(st->mu);
            if (st->spawn_sent) return;
        }

        // StartGame 改为运行时按协议字段构造（不再回放抓包 blob）。
        // 逐字段核对过：生成包与实抓包结构完全一致，总长 1073 vs 1082 的差异只来自
        // 字段值大小（runtime id / spawn / daylock / enchant seed 的 varint 长度），
        // 不是字段错位，因此不再用「长度 == 1082」做闸门。
        static const std::vector<uint8_t> kStartGameBuilt = BuildStartGamePacket(m_cfg);
        const bool spawn_ok = SendPayloadPacket(st, 11, kStartGameBuilt);
        if (spawn_ok) {
            std::lock_guard<std::mutex> lk(st->mu);
            st->spawn_sent = true;
        }
        LOG(LOG_VERBOSE, "[TanHost] -> StartGame bytes=", kStartGameBuilt.size(),
            spawn_ok ? "" : " (send failed)");
    }

    void OnGuestInitialised(const std::shared_ptr<HostGuest>& st) {
        {
            std::lock_guard<std::mutex> lk(st->mu);
            if (st->spawned) return;
            st->spawned = true;
        }
        // 进入世界后改用独立发送线程（登录阶段的小包仍同步发，时序不变）。
        StartGuestSender(st);
        // PlayStatus(PlayerSpawn) 已在 RequestChunkRadius 阶段提前下发（客户端发 id=113
        // 的前提），这里不再重复发送。
        WriteHostStatus("guest-spawned", "from=" + st->from);
        HostPrint("玩家已进入世界：" + st->from);
        if (m_auto_transfer.load(std::memory_order_acquire)) {
            TransferOne(st);   // 开关打开：id=113 到达时立即自动转服
        }
    }

    // 下发 Transfer（幂等）。host 为空时用建房配置里的目标；返回是否已成功投递。
    // 失败会清掉标记，允许后续流程点重试。
    bool SendTransfer(const std::shared_ptr<HostGuest>& st,
                      const std::string& host = std::string(), int port = 0) {
        // 桥接模式：客人会话由目标服务器接管，本端发不出可解析的 Transfer
        // （且目标通常是局域网地址，外部客人也无法直连）。保留普通模式的转服。
        if (BridgeEnabled()) return false;
        // 目标解析：显式参数 > 全局目标文件（可随时改） > 建房参数。
        std::string th = host;
        int tp = port;
        if (th.empty() && !LoadGlobalTarget(&th, &tp)) {
            th = m_cfg.transfer_host;
            tp = m_cfg.transfer_port;
        }
        {
            std::lock_guard<std::mutex> lk(st->mu);
            if (st->transfer_sent) return true;   // 已发过
            if (th.empty()) return false;
            st->transfer_sent = true;
        }
        Transfer pkt;
        pkt.ServerAddress = th;
        pkt.Port = (uint16_t)tp;
        pkt.ReloadWorld = false;
        std::vector<uint8_t> payload;
        auto serialized = pkt.Serializ();   // 已包含 varint(id)
        if (!serialized.empty() && serialized[0] == (uint8_t)IDTransfer) {
            payload.assign(serialized.begin() + 1, serialized.end());
        }
        else {
            payload.assign(serialized.begin(), serialized.end());
        }
        if (!SendMc(st, McMessage(McContent(85, payload)))) {
            {
                std::lock_guard<std::mutex> lk(st->mu);
                st->transfer_sent = false;   // 没真正发出去，允许再点「主动转服」重试
            }
            LOG(LOG_WARN, "[TanHost] Transfer 发送失败（可靠通道未就绪）");
            return false;
        }
        const std::string target = th + ":" + std::to_string(tp);
        LOG(LOG_INFO, "[TanHost] Transfer -> ", st->from, " @ ", target);
        WriteHostStatus("transfer-sent", "from=" + st->from + " -> " + target);
        HostPrint("已向玩家 " + st->from + " 下发 Transfer -> " + target);
        return true;
    }

    // 进入世界后：入队交给每客人的发送线程；登录阶段仍未启动线程，走同步发送
    // （握手/PlayStatus 的时序与“发送成功后再置位”的语义不变）。
    bool SendMc(const std::shared_ptr<HostGuest>& st, const std::vector<uint8_t>& message,
                bool allow_compress = true, bool encrypt = true) {
        return SendMc(st, std::vector<uint8_t>(message), allow_compress, encrypt);
    }

    bool SendMc(const std::shared_ptr<HostGuest>& st, std::vector<uint8_t>&& message,
                bool allow_compress = true, bool encrypt = true) {
        {
            std::unique_lock<std::mutex> lk(st->out_mu);
            if (st->out_running) {
                // ⚠ 单条消息超过队列上限时，原来的谓词 out_bytes + size <= 上限 恒假，
                // 而 out_running 仍为真 ⇒ 调用线程（可能是 TickLoop 或插件线程）永久阻塞。
                // 入队前先显式拒绝超大单包（16MB 级只可能是构造错误，不是正常负载）。
                if (message.size() > kMaxOutQueueBytes) {
                    LOG(LOG_WARN, "[TanHost] SendMc: dropping oversized message, size=",
                        message.size(), ", limit=", kMaxOutQueueBytes);
                    return false;
                }
                // 背压等待加 200ms 超时：谓词为真才继续，超时则按失败返回，
                // 绝不让调用线程无限期挂住（同一工程 NetherNet 侧是置会话失效）。
                const bool ready = st->out_cv.wait_for(lk, std::chrono::milliseconds(200), [&] {
                    return !st->out_running ||
                        st->out_bytes + message.size() <= kMaxOutQueueBytes;
                });
                if (!ready || !st->out_running) {
                    LOG(LOG_WARN, "[TanHost] SendMc: out queue backpressure timeout, size=",
                        message.size(), ", queued=", st->out_bytes);
                    return false;
                }
                st->out_bytes += message.size();
                st->out_queue.push_back({ std::move(message), allow_compress, encrypt });
                lk.unlock();
                st->out_cv.notify_all();
                return true;
            }
        }
        // 压缩流是跨消息持久流、加解密是跨消息连续的密钥流，两者都要求
        // 「压缩/签名/加密/发送」整体串行，否则对端的流立即错位。
        std::lock_guard<std::mutex> send_lock(st->send_mu);
        return SendMcLocked(st, message, allow_compress, encrypt);
    }

    static constexpr size_t kMaxOutQueueBytes = 16 * 1024 * 1024;

    void StartGuestSender(const std::shared_ptr<HostGuest>& st) {
        {
            std::lock_guard<std::mutex> lk(st->out_mu);
            if (st->out_running) return;
            st->out_running = true;
        }
        std::weak_ptr<HostServerImpl> weak_self = shared_from_this();
        std::weak_ptr<HostGuest> weak_st = st;
        st->out_thread = std::thread([weak_self, weak_st] {
            auto self = weak_self.lock();
            if (!self) return;
            self->GuestSenderLoop(weak_st);
        });
        st->out_thread_id = st->out_thread.get_id();
    }

    bool SendMcSync(const std::shared_ptr<HostGuest>& st, const std::vector<uint8_t>& message,
                    bool allow_compress, bool encrypt) {
        std::lock_guard<std::mutex> send_lock(st->send_mu);
        return SendMcLocked(st, message, allow_compress, encrypt);
    }

    void GuestSenderLoop(std::weak_ptr<HostGuest> weak_st) {
        while (true) {
            auto st = weak_st.lock();
            if (!st) return;
            HostGuest::OutMsg msg{};
            {
                std::unique_lock<std::mutex> lk(st->out_mu);
                st->out_cv.wait(lk, [&] {
                    return !st->out_running || !st->out_queue.empty();
                });
                if (st->out_queue.empty()) {
                    if (!st->out_running) return;
                    continue;
                }
                msg = std::move(st->out_queue.front());
                st->out_queue.pop_front();
                st->out_bytes -= msg.data.size();
            }
            st->out_cv.notify_all();
            SendMcSync(st, msg.data, msg.allow_compress, msg.encrypt);
        }
    }

    // 调用方必须已持 st->send_mu（SendMc 与握手发送路径共用本函数）。
    bool SendMcLocked(const std::shared_ptr<HostGuest>& st, const std::vector<uint8_t>& message,
                      bool allow_compress, bool encrypt) {
        std::shared_ptr<rtc::DataChannel> dc;
        bool compress_now = false;
        bool secure_now = false;
        {
            std::lock_guard<std::mutex> lk(st->mu);
            // ⚠ 不用 reliable_open 作闸门：onOpen 与 onMessage 可能并发，
            //   收到消息本身就证明通道已打开；只认已登记的 dc 指针即可。
            if (!st->reliable) return false;
            if (st->reliable_closed) return false;   // 通道已关闭：别再逐段尝试
            dc = st->reliable;
            compress_now = allow_compress && st->compression_enabled && st->comp;
            secure_now = encrypt && st->secure;
        }

        // thread_local 复用：每个客人一个收/发线程，稳态下不再每条消息重新分配。
        thread_local std::vector<uint8_t> data;
        data.clear();
        if (compress_now) {
            // 直接压进最终缓冲：省掉原来 compressed -> data 的一次整包拷贝。
            if (!st->comp->CompressInto(message, data)) {
                LOG(LOG_WARN, "[TanHost] 压缩待发包失败");
                return false;
            }
        }
        else {
            // 不压缩时仍需一份可变副本（下面的签名/加密会原地改写）。
            data.assign(message.begin(), message.end());
        }

        // 出向加密（与客户端 ConnectInstance 的发送侧同构）：
        // 追加 SHA256(LE64(send_num) + 压缩后数据 + 会话密钥) 的前 8 字节，再整体加密。
        if (secure_now) {
            uint8_t sign[8];
            {
                std::lock_guard<std::mutex> lk(st->mu);
                if (!st->send_cipher || st->session_key.empty()) {
                    LOG(LOG_ERROR, "[TanHost] 会话已加密但发送密钥缺失，丢弃待发包");
                    return false;
                }
                // 直接引用会话密钥（握手后不再变化），省掉每条消息一次 32 字节拷贝。
                if (!ComputeGcmSign(data, st->session_key, st->send_num, sign)) {
                    LOG(LOG_ERROR, "[TanHost] GCM 签名计算失败，丢弃待发包");
                    return false;
                }
            }
            data.insert(data.end(), sign, sign + 8);
            if (!st->send_cipher->encrypt(data)) {
                LOG(LOG_ERROR, "[TanHost] AES-GCM 加密失败，丢弃待发包");
                return false;
            }
            std::lock_guard<std::mutex> lk(st->mu);
            st->send_num++;
        }

        // NetherNet 分段：每帧 1 字节「剩余段数」+ 最多 10000 字节载荷。
        const size_t segment = 10000;
        const size_t total = (data.size() + segment - 1) / segment;
        if (total == 0 || total > 256) return false;
        thread_local std::vector<uint8_t> frame;
        frame.clear();
        frame.reserve(1 + segment);
        int remaining = (int)total - 1;
        try {
            for (size_t offset = 0; offset < data.size(); offset += segment) {
                const size_t n = (std::min)(segment, data.size() - offset);
                frame.clear();
                frame.push_back((uint8_t)remaining);
                frame.insert(frame.end(), data.begin() + offset, data.begin() + offset + n);
                if (!dc->send(reinterpret_cast<const std::byte*>(frame.data()), frame.size())) {
                    // libdatachannel 的 false 只代表“已排入 SCTP 发送队列”（对端读得慢/
                    // 缓冲满），消息本身没有丢；此时必须继续排剩余段，否则客户端会收到
                    // 半条 NetherNet 消息，后续包全部解析失败。只有通道真的关闭才放弃。
                    if (!dc->isOpen()) {
                        LOG(LOG_WARN, "[TanHost] dc->send 失败且通道已关闭，段=", remaining);
                        return false;
                    }
                }
                --remaining;
            }
        }
        catch (const std::exception& e) {
            LOG(LOG_WARN, "[TanHost] dc->send failed: ", e.what());
            return false;
        }
        return true;
    }

    void SendControl(int type) {
        Json::Value root;
        root["Type"] = type;
        Json::StreamWriterBuilder b;
        b["indentation"] = "";
        SendWs(Json::writeString(b, root));
    }

    void SendWs(const std::string& payload) {
        std::shared_ptr<WebSocketClient> ws;
        {
            std::lock_guard<std::mutex> lk(m_ws_mutex);
            ws = m_ws;
        }
        if (ws && ws->isConnected()) {
            ws->sendData(payload);
        }
    }

    void SendType1(const std::string& to, const std::string& message) {
        uint64_t to_num = 0;
        try {
            to_num = std::stoull(to);
        }
        catch (...) {
            LOG(LOG_WARN, "[TanHost] invalid guest nethernet id '", to, "'");
            return;
        }
        Json::Value root;
        root["Type"] = 1;
        root["To"] = static_cast<Json::UInt64>(to_num);
        root["From"] = m_cfg.host_nid;
        root["Message"] = message;
        root["MessageId"] = RandomGuid();
        Json::StreamWriterBuilder b;
        b["indentation"] = "";
        SendWs(Json::writeString(b, root));
    }

    // 桥接目标断开后回收客人会话：从 m_guests 摘除并关闭 PeerConnection。
    // 必须在 TickLoop（主线程）执行：桥接线程自己不能销毁 HostGuest，
    // 否则 ~GuestBridge -> Stop() 会 join 到当前线程自身。
    void SweepLostBridges() {
        std::vector<std::shared_ptr<HostGuest>> lost;
        {
            std::lock_guard<std::mutex> lk(m_guests_mutex);
            for (auto it = m_guests.begin(); it != m_guests.end();) {
                // 手动断开目标连接的客人要留在房间里，不能因为 target Lost 被回收。
                if (it->second->target
                    && !it->second->target_detached.load(std::memory_order_acquire)
                    && it->second->target->Lost()) {
                    lost.push_back(it->second);
                    it = m_guests.erase(it);
                    m_guests_dirty.store(true, std::memory_order_release);
                }
                else {
                    ++it;
                }
            }
        }
        for (auto& st : lost) {
            LOG(LOG_WARN, "[TanHost] 桥接目标已断开，关闭客人会话: ", st->from);
            // 先给客人发一条明确的断开提示（本地会话是明文+压缩通道，可正常解析），
            // 延迟关闭通道给 SCTP 一点时间把提示发出去。
            SendDisconnectPacket(st, 55, "与目标服务器的连接已断开");
            std::shared_ptr<rtc::DataChannel> dc;
            std::shared_ptr<rtc::PeerConnection> pc;
            {
                std::lock_guard<std::mutex> lk(st->mu);
                dc = st->reliable;
                pc = st->pc;
            }
            std::thread([dc, pc] {
                std::this_thread::sleep_for(std::chrono::milliseconds(150));
                if (dc) { try { dc->close(); } catch (...) {} }
                if (pc) { try { pc->close(); } catch (...) {} }
            }).detach();
        }
    }

    void TickLoop() {
        bool was_connected = false;
        while (m_running.load(std::memory_order_acquire)) {
            {
                std::unique_lock<std::mutex> lk(m_ws_state_mutex);
                m_ws_state_cv.wait_for(lk, std::chrono::milliseconds(500));
            }
            if (!m_running.load(std::memory_order_acquire)) break;
            const Clock::time_point now = Clock::now();

            // 在线玩家列表有变化时，覆盖写 tan_host.guests 供启动器展示。
            // 桥接模式还要反映「目标服务器状态」（登录中/已就绪/已断开）：
            // 状态由目标线程异步变化，这里每秒刷新一次文件（内容很小）。
            if (BridgeEnabled() && now >= m_next_guests_refresh) {
                m_guests_dirty.store(true, std::memory_order_release);
                m_next_guests_refresh = now + std::chrono::seconds(1);
            }
            if (m_guests_dirty.exchange(false, std::memory_order_acq_rel)) {
                WriteGuestsFile();
            }

            // 桥接模式下目标服务器断开：在主线程回收客人会话。
            // 不能在桥接线程里回收 —— 销毁 HostGuest 会 join 到桥接线程自身。
            if (BridgeEnabled()) SweepLostBridges();

            // 插件：进/离房钩子、客户端包派发、发包/转服/踢出指令冲刷。
            m_api.Poll();

            if (!m_ws_connected.load(std::memory_order_acquire)) {
                if (was_connected) {
                    // 刚掉线：退避 3s 再重连，避免故障抖动时打满信令服。
                    m_next_connect = now + std::chrono::seconds(3);
                }
                was_connected = false;
                if (now >= m_next_connect) {
                    LOG(LOG_INFO, "[TanHost] reconnecting signaling websocket");
                    std::string err;
                    ConnectWs(&err);
                    m_next_connect = now + std::chrono::seconds(3);
                }
                continue;
            }
            was_connected = true;

            if (m_ws_just_connected.exchange(false, std::memory_order_acq_rel)) {
                int refresh = m_turn_refresh_sec.load(std::memory_order_acquire);
                if (refresh < 60) refresh = 60;
                SendControl(2);   // 请求 TURN 凭据
                m_next_ping = now + std::chrono::seconds(15);
                m_next_turn = now + std::chrono::seconds(refresh);
            }
            if (now >= m_next_ping) {
                SendControl(0);
                m_next_ping = now + std::chrono::seconds(15);
            }
            if (now >= m_next_turn) {
                SendControl(2);
                int refresh = m_turn_refresh_sec.load(std::memory_order_acquire);
                if (refresh < 60) refresh = 60;
                m_next_turn = now + std::chrono::seconds(refresh);
            }
        }
    }

    HostConfig m_cfg;
    std::string m_path;

    std::atomic<bool> m_running{ false };
    std::atomic<bool> m_ws_connected{ false };
    std::atomic<bool> m_ws_just_connected{ false };
    std::atomic<int> m_turn_refresh_sec{ 300 };
    std::atomic<uint64_t> m_ws_gen{ 0 };

    std::mutex m_ws_mutex;
    std::shared_ptr<WebSocketClient> m_ws;

    std::mutex m_ws_state_mutex;
    std::condition_variable m_ws_state_cv;

    std::mutex m_ice_mutex;
    std::condition_variable m_turn_cv;
    std::vector<std::string> m_ice_servers;
    bool m_have_turn = false;

    std::mutex m_guests_mutex;
    std::map<std::string, std::shared_ptr<HostGuest>> m_guests;
    std::atomic<bool> m_guests_dirty{ false };   // 在线玩家列表有变化，TickLoop 负责落盘
    std::atomic<bool> m_auto_transfer{ false };  // 主动转服开关（tan_host.auto_transfer 存在 = 开）
    // 桥接模式：StartGame 后延迟转发秒数（0 = 立即转发）；建房参数初始化，运行期可改。
    std::atomic<int> m_forward_delay_seconds{ 3 };
    // 手动模式：进入世界后挂起，等 OpenForward 放行。
    std::atomic<bool> m_manual_forward{ false };
    // 在线玩家列表缓存：内容未变时跳过每秒一次的落盘。
    std::string m_last_guests_json;   // 仅 TickLoop 线程访问
    std::mutex m_nid_player_mutex;
    std::map<std::string, uint32_t> m_nid_player;   // NetherNetID -> player id（配置页展示用）
    std::map<std::string, std::vector<std::string>> m_pending_candidates;

    TanApi m_api;   // C++ 插件宿主（加载 plugins/*.dll，回调在 TickLoop 线程）

    std::thread m_thread;
    Clock::time_point m_next_connect = Clock::now();
    Clock::time_point m_next_ping = Clock::now();
    Clock::time_point m_next_turn = Clock::now();
    Clock::time_point m_next_guests_refresh = Clock::now();
};

std::shared_ptr<HostServer> HostServer::Create(const HostConfig& cfg) {
    return std::make_shared<HostServerImpl>(cfg);
}

} // namespace tanhost