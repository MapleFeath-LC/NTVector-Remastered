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
#include "Network/TanHostControl.h"
#include "Network/TanHostRuntime.h"
#include "Network/TanHostServer.h"
#include "Network/TanHostUtil.h"
#include "Network/TanRoom.h"

namespace {

using namespace tanhost;

// Tan 帧/包体编解码统一来自 Network/TanCodec.h（与 TanLobby.cpp 共用）。
using tanproto::ChaCha8;
using tanproto::Cursor;
using tanproto::be16;
using tanproto::be32;
using tanproto::be64;
using tanproto::str_utf16;
using tanproto::str_u8;
using tanproto::encode_frame;
using tanproto::decode_frame;
using tanproto::kNonce;

//  RakNet 裸连接（只收发 Tan 自定义帧）

//  隐藏自检：只跑「桥接客户端侧」登录，不建房、不碰 Tan 账号
//  VECTOR_BRIDGE_SELFTEST=host:port 时由 TanHostRun 直接调用。
//  用途：在真实 Geyser/BDS 上验证自签登录链、握手与资源包流程；
//  收到 StartGame 即成功。
int RunBridgeSelfTest(const std::string& target) {
    const size_t colon = target.rfind(':');
    if (colon == std::string::npos) {
        HostPrint("自检目标应为 host:port");
        return 1;
    }
    std::string host = target.substr(0, colon);
    int port = 0;
    try { port = std::stoi(target.substr(colon + 1)); }
    catch (...) { port = 0; }
    if (host.empty() || port <= 0 || port > 65535) {
        HostPrint("自检目标端口非法");
        return 1;
    }

    const std::string skin = ReadTextFile("skin_data.json");
    // 自检不经过 TanHostRun 的版本映射；默认按当前启动器建房版本（1.21.130.0 = 898）。
    MinecraftBedrockProtocolVersion = 898;
    HostPrint("桥接登录自检：目标 " + host + ":" + std::to_string(port)
              + "，皮肤 " + std::to_string(skin.size()) + " 字节，协议 898");
    auto session = std::make_shared<BridgeTargetSession>(
        host, port, "VectorBridgeTest", skin, "selftest", 898,
        [](const std::vector<uint8_t>& message) {
            LOG(LOG_INFO, "[SelfTest] 收到可转发给客人的消息 ", message.size(), " 字节");
            return true;
        });
    session->Start();
    const Clock::time_point deadline = Clock::now() + std::chrono::seconds(25);
    while (Clock::now() < deadline) {
        if (session->Ready()) {
            // 再发一个网易 898 布局的 Animate（Swing / runtimeId=0 / data=0 /
            // optional=1 + "mine" + 额外 0x01），验证 Geyser 扩展的 v898_netease
            // 序列化器接受该布局：布局错时 Geyser 会以 MALFORMED_PACKET 直接断开。
            std::vector<uint8_t> content;
            AppendVarUInt(content, 44);
            content.push_back(0x01);
            content.push_back(0x00);                  // runtimeId varlong = 0
            content.insert(content.end(), 4, 0x00);   // data float = 0
            content.push_back(0x01);                  // optional swingSource 存在
            content.push_back(0x04);                  // "mine"
            content.push_back('m'); content.push_back('i');
            content.push_back('n'); content.push_back('e');
            content.push_back(0x01);                  // 网易额外尾字节
            std::vector<uint8_t> message;
            AppendVarUInt(message, (uint32_t)content.size());
            message.insert(message.end(), content.begin(), content.end());
            session->SendToServer(message);
            RakSleep(1500);
            if (session->Lost()) {
                HostPrint("桥接登录自检失败：目标服务器拒绝了 Animate 布局");
                session->Stop();
                return 1;
            }
            HostPrint("桥接登录自检成功：已收到 StartGame，Animate 布局被接受");
            session->Stop();
            return 0;
        }
        if (session->Lost()) {
            HostPrint("桥接登录自检失败：目标会话中断（详见上方日志）");
            session->Stop();
            return 1;
        }
        RakSleep(5);
    }
    HostPrint("桥接登录自检失败：25 秒内未收到 StartGame");
    session->Stop();
    return 1;
}

} // namespace

//  公开入口

int TanHostRun(const std::string& host_info_json) {
    // 隐藏自检：VECTOR_BRIDGE_SELFTEST=host:port 时只验证桥接客户端侧登录，
    // 不建房、不接触 Tan 账号（用于在真实 Geyser/BDS 上排查登录链路）。
    if (const char* selftest = std::getenv("VECTOR_BRIDGE_SELFTEST"); selftest && *selftest) {
        return RunBridgeSelfTest(std::string(selftest));
    }

    HostConfig cfg;
    std::string err;
    if (host_info_json.empty()) {
        WriteFailResult("bad_params", "缺少建房参数（请使用启动器的「建房」按钮）");
        WriteHostStatus("bad-params", "empty");
        return 1;
    }
    if (!ParseHostInfo(host_info_json, &cfg, &err)) {
        LOG(LOG_ERROR, "[TanHost] bad host info: ", err);
        WriteFailResult("bad_params", err);
        WriteHostStatus("bad-params", err);
        return 1;
    }

    // 桥接目标是可选的：host info 没带时读工作目录的 tan_host_bridge.json。
    // 没有该文件 = 普通房间模式（最小会话 + Transfer 转服），行为与以前完全一致。
    if (cfg.bridge_host.empty()) {
        LoadBridgeTarget(&cfg.bridge_host, &cfg.bridge_port,
                         &cfg.forward_delay_seconds, &cfg.forward_manual);
    }
    if (!cfg.bridge_host.empty() && (cfg.bridge_port <= 0 || cfg.bridge_port > 65535)) {
        LOG(LOG_ERROR, "[TanHost] bridge_port 无效: ", cfg.bridge_port);
        WriteFailResult("bad_params", "bridge_port 需在 1..65535");
        WriteHostStatus("bad-params", "bridge_port");
        return 1;
    }

    HostPrint("正在创建本地联机房间（节点 " + cfg.raknet_ip + ":"
              + std::to_string(cfg.raknet_port) + "）...");
    if (!cfg.bridge_host.empty()) {
        HostPrint("桥接模式：玩家数据包将原样转发到 " + cfg.bridge_host + ":"
                  + std::to_string(cfg.bridge_port) + "（不做任何处理）");
        if (cfg.forward_manual) {
            HostPrint("进入节奏：手动（玩家进入世界后挂起，启动器点「开始转发」才继续）");
        }
        else if (cfg.forward_delay_seconds > 0) {
            HostPrint("进入节奏：目标 StartGame 立即下发（先进入世界），之后的数据包延迟 "
                      + std::to_string(cfg.forward_delay_seconds) + " 秒自动转发");
        }
    }
    else {
        HostPrint("普通模式：房间最小会话 + Transfer 转服");
    }

    // 桥接目标连通性自检（只影响日志，不影响建房）：放到后台线程，避免「建房」多等
    // 一次 UDP 探测（目标未开机时最长 3s）。失败也继续建房 —— 目标可能晚开机，
    // 客人进房时每会话还会重新建连。
    if (!cfg.bridge_host.empty()) {
        const std::string target = cfg.bridge_host + ":" + std::to_string(cfg.bridge_port);
        std::thread([target, host = cfg.bridge_host, port = cfg.bridge_port] {
            std::string detail;
            const bool ok = TestBridgeTarget(host, port, 3000, &detail);
            if (ok) {
                LOG(LOG_INFO, "[TanHost] 桥接目标连通性测试通过: ", target, " ", detail);
                HostPrint("桥接目标连通性测试通过：" + target + "（" + detail + "）");
            }
            else {
                LOG(LOG_WARN, "[TanHost] 桥接目标连通性测试失败: ", target, " ", detail);
                HostPrint("桥接目标连通性测试失败：" + target + "（" + detail
                          + "），建房继续，客人进房时会重试");
            }
        }).detach();
    }
    CrashGuard::SetPhase("tan-host");

    // 插件发 Text 时按房间版本选线格式（1.21.130 = 898，其余按 860）。
    // 建房版本允许三段/四段（1.21.130 / 1.21.130.0），按前缀判断。
    if (cfg.game_version.compare(0, 8, "1.21.130") == 0) {
        MinecraftBedrockProtocolVersion = 898;
    }
    else if (cfg.game_version.compare(0, 8, "1.21.120") == 0) {
        MinecraftBedrockProtocolVersion = 860;
    }

    TanPeer peer;
    std::unique_ptr<ChaCha8> enc;
    std::unique_ptr<ChaCha8> dec;
    uint32_t room_id = 0;
    int create_code = -1;
    if (!CreateTanRoom(cfg, &peer, &enc, &dec, &room_id, &create_code, &err)) {
        LOG(LOG_ERROR, "[TanHost] create room failed: ", err);
        Json::Value extra;
        extra["create_code"] = create_code;
        WriteFailResult(create_code == 7 ? "need_vip" : "create_failed", err, &extra);
        WriteHostStatus("create-failed", err);
        peer.Close();
        HostPrint("建房失败：" + err);
        return 1;
    }

    WriteHostStatus("room-created", "room_id=" + std::to_string(room_id));
    CrashGuard::SetPhase("tan-host-signaling");
    HostPrint("房间已创建：房间号 " + std::to_string(room_id));
    HostPrint("房主版本：" + cfg.game_version + "（进房客户端需与此一致）");
    HostPrint("房主 NetherNetID：" + cfg.host_nid);

    {
        Json::Value r;
        r["ok"] = true;
        r["phase"] = "created";
        r["room_id"] = (Json::UInt)room_id;
        r["host_nethernet_id"] = cfg.host_nid;
        r["transfer_host"] = cfg.transfer_host;
        r["transfer_port"] = cfg.transfer_port;
        r["bridge_host"] = cfg.bridge_host;
        r["bridge_port"] = cfg.bridge_port;
        WriteHostResult(r);
    }

    cfg.room_id = room_id;
    auto server = HostServer::Create(cfg);
    bool sig_ok = server->Start(&err);
    if (!sig_ok) {
        LOG(LOG_ERROR, "[TanHost] signaling start failed: ", err);
        Json::Value extra;
        extra["room_id"] = (Json::UInt)room_id;
        WriteFailResult("signaling", err, &extra);
        WriteHostStatus("signaling-failed", err);
        server->Stop();
        peer.Close();
        HostPrint("信令连接失败：" + err);
        return 1;
    }

    std::atomic<bool> stop{ false };
    std::atomic<int> exit_code{ 0 };
    std::mutex stop_mutex;
    std::string stop_reason;
    HostControlState controls;   // 控制文件轮询状态（主线程独占）

    // Tan 循环：NewGuest -> 回复 NotifyServerReady；Leave/Kick/断线 -> 结束。
    std::thread tan_thread([&] {
        auto finish = [&](int code, const std::string& outcome, const std::string& error) {
            {
                std::lock_guard<std::mutex> lk(stop_mutex);
                if (stop_reason.empty()) stop_reason = error;
            }
            Json::Value extra;
            extra["room_id"] = (Json::UInt)room_id;
            WriteFailResult(outcome, error, &extra);
            WriteHostStatus("room-closed", error);
            exit_code.store(code, std::memory_order_release);
            stop.store(true, std::memory_order_release);
        };

        while (!stop.load(std::memory_order_acquire)) {
            std::string frame;
            const Clock::time_point deadline = Clock::now() + std::chrono::milliseconds(300);
            std::string recv_err;
            if (!peer.Recv(&frame, deadline, &recv_err)) {
                if (peer.Disconnected()) {
                    finish(1, "network", "Tan 连接已断开");
                    break;
                }
                continue;
            }
            uint16_t id = 0;
            std::string payload;
            if (!decode_frame(frame, dec.get(), &id, &payload, &err)) {
                LOG(LOG_WARN, "[TanHost] decode tan frame failed: ", err);
                continue;
            }
            if (id == kTanNewGuestResponse) {
                Cursor c(payload);
                uint32_t player_id = 0;
                std::string guest_nid;
                bool support_compress = false;
                if (!c.u32(&player_id) || !c.str_utf16(&guest_nid) || !c.boolean(&support_compress)) {
                    LOG(LOG_WARN, "[TanHost] TanNewGuestResponse 解析失败");
                    continue;
                }
                HostPrint("有玩家进入房间：" + guest_nid + "（player=" +
                          std::to_string(player_id) + "）");
                server->NoteGuestPlayer(guest_nid, player_id);

                // 房主的「就绪」回复：四个 StringUTF + 一个 Bool。
                // NetherNetID 是客人在信令里要连的 To。
                std::string ready;
                ready += str_utf16("127.0.0.1|19132");
                ready += str_utf16("");
                ready += str_utf16("");
                ready += str_utf16(cfg.host_nid);
                ready += (char)1;
                if (!peer.Send(encode_frame(kTanNotifyServerReady, ready, enc.get()))) {
                    LOG(LOG_ERROR, "[TanHost] send TanNotifyServerReady failed");
                }
                else {
                    LOG(LOG_VERBOSE, "[TanHost] TanNotifyServerReady sent to ", guest_nid);
                }
            }
            else if (id == kTanLeaveRoomResponse) {
                LOG(LOG_INFO, "[TanHost] a guest left the room");
            }
            else if (id == kTanKickOutResponse) {
                finish(1, "kicked", "房主会话被 Tan 传输服踢出（账号可能在别处登录）");
                break;
            }
            else {
                LOG(LOG_VERBOSE, "[TanHost] tan packet id=", id);
            }
        }
    });

    HostPrint("房间已就绪。按回车关闭房间，或在启动器里停止。");

    // 主线程只做控制文件检查（Enter / tan_host.* / Ctrl+C）。
    while (!stop.load(std::memory_order_acquire) &&
           !Params::exitRequested.load(std::memory_order_acquire)) {
#ifdef _WIN32
        if (_kbhit()) {
            const int ch = _getch();
            if (ch == '\r' || ch == '\n' || ch == 27 || ch == 'q' || ch == 'Q') {
                stop.store(true, std::memory_order_release);
                break;
            }
        }
#endif
        // 停止 / 主动转服开关 / 转服 / 踢出 / 断开 / 发包 / 聊天：全部由控制模块处理。
        if (PollHostControls(*server, &controls)) {
            stop.store(true, std::memory_order_release);
            break;
        }
        // 控制文件轮询 50ms：转服/踢人/停止指令的响应更快；检查本身只是几次文件存在判断。
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }

    if (!stop.load(std::memory_order_acquire)) {
        exit_code.store(Params::exitCode.load(std::memory_order_relaxed), std::memory_order_release);
        stop.store(true, std::memory_order_release);
    }

    server->Stop();
    tan_thread.join();
    peer.Close();

    if (exit_code.load(std::memory_order_acquire) == 0) {
        Json::Value r;
        r["ok"] = true;
        r["phase"] = "stopped";
        r["room_id"] = (Json::UInt)room_id;
        r["host_nethernet_id"] = cfg.host_nid;
        WriteHostResult(r);
        WriteHostStatus("stopped", "用户关闭房间");
        HostPrint("房间已关闭");
    }
    else {
        std::string reason;
        {
            std::lock_guard<std::mutex> lk(stop_mutex);
            reason = stop_reason;
        }
        HostPrint(std::string("房间已关闭（") + (reason.empty() ? "异常" : reason) + "）");
    }
    return exit_code.load(std::memory_order_acquire);
}
