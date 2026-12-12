#pragma once

// 房主侧单个客人会话：NetherNet 数据通道、压缩/加密状态、假世界过渡标记。
// 从 TanHostServer.cpp 拆出，供会话/发包/控制等模块共用。

#include "Crypto/AES_GCM.h"
#include <chrono>
#include "Crypto/ZlibStreamCompressor.h"
#include "Network/TanBridgeTarget.h"
#include "Network/TanHostUtil.h"   // Clock

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <openssl/evp.h>
#include <rtc/rtc.hpp>

namespace tanhost {

struct HostGuest {
    std::string from;      // 客人 NetherNetID（信令 From）
    std::string conn_id;   // 客人分配的 ConnectionID
    std::shared_ptr<rtc::PeerConnection> pc;
    std::shared_ptr<rtc::DataChannel> reliable;
    // ⚠ 必须持有 UnreliableDataChannel 的强引用：libdatachannel 的 PeerConnection
    //   内部只存 weak_ptr，onDataChannel 回调返回后若本地不留引用，通道对象立刻析构，
    //   析构函数会 close() 该 SCTP 流；客户端把「任一通道关闭」视为整条 NetherNet
    //   连接失效，随即关闭 PeerConnection（表现为 Login 后立刻 state=3/5、不发 id=4）。
    std::shared_ptr<rtc::DataChannel> unreliable;

    // 桥接模式（可选）：本客人的目标服务器会话（登录成功后创建）。
    // 为空 = 普通模式（房间最小会话 + Transfer 转服），非桥接路径完全不受影响。
    std::shared_ptr<BridgeTargetSession> target;
    // 手动断开目标连接后置位：客人留在房间里，SweepLostBridges 不会因此关闭客人会话。
    std::atomic<bool> target_detached{ false };
    std::string player_name;   // 从客人 Login 链解析出的显示名（桥接登录用）
    // 客人 Login 里 clientData/skin JWT 的原始 JSON（含 DeviceOS/DeviceModel/语言等）。
    // 桥接登录把它原样作为目标服务器的皮肤数据，Geyser 据此显示真实的客户端平台，
    // 而不是房主本机 skin_data.json 里的 Windows。
    std::string client_skin_json;
    uint32_t client_protocol = 0;  // 客人 RequestNetworkSettings 里的协议号（决定目标登录版本）

    std::mutex mu;
    std::mutex send_mu;       // 串行化「压缩 + dc->send」，保证压缩流与发送顺序一致
    bool reliable_open = false;
    bool reliable_closed = false;   // onClosed 置位：SendMc 直接失败，不再逐段重试刷屏
    bool transfer_sent = false;
    // 自动转服失败后的重试时刷：MaybeAutoTransfer 每包都会调，
    // 不限流就会按包率反复读目标配置 + 发 Transfer 包。
    std::chrono::steady_clock::time_point transfer_retry_at{};
    bool login_handled = false;
    bool spawn_sent = false;
    bool spawned = false;
    std::vector<uint8_t> recv_buf;
    int recv_expected = -1;

    // NetEase 压缩（NetworkSettings 算法 2：跨消息持久 raw deflate 流）。
    // comp 用于本端 -> 客户端，decomp 用于客户端 -> 本端，两者互不相干。
    bool compression_enabled = false;
    std::unique_ptr<ZlibStreamCompressor> comp;
    std::unique_ptr<ZlibStreamCompressor> decomp;

    // 加密会话（ServerToClientHandshake 之后）。
    // 收发各是一条**跨消息连续**的 AES-256-GCM 密钥流：每条消息消耗与自身等长的
    // 密钥流，顺序与长度必须与对端严格一致，因此不能按 NetherNet 分段分别加解密，
    // 只能在「整条消息重组完成」后处理一次。
    bool secure = false;                     // 密钥已建立：出/入向均需加解密
    bool play_status_sent = false;
    bool pack_stack_sent = false;             // 已按 ResourcePackClientResponse(HaveAllPacks) 回过 ResourcePackStack
    bool chunk_radius_answered = false;       // 已按 RequestChunkRadius 回过 ChunkRadiusUpdated + PlayStatus(3)
    std::vector<uint8_t> session_key;        // SHA256(salt || ECDH 共享密钥) = 32 字节
    std::unique_ptr<AesGcm> send_cipher;     // 仅 send_mu 下使用
    std::unique_ptr<AesGcm> recv_cipher;     // 仅消息回调线程、st->mu 下使用
    uint64_t send_num = 0;
    uint64_t recv_num = 0;

    // 握手临时密钥（每个客人一份）：server_key 归本结构所有。
    EVP_PKEY* server_key = nullptr;
    std::string server_pub_b64;              // JWT header 的 x5u（SPKI DER 的标准 base64）
    std::string salt_b64;
    std::vector<uint8_t> salt;

    // 进入世界后的独立发包线程：压缩 + dc->send 不再占用 NetherNet 回调/主线程。
    struct OutMsg {
        std::vector<uint8_t> data;
        bool allow_compress;
        bool encrypt;
    };
    std::mutex out_mu;
    std::condition_variable out_cv;
    std::deque<OutMsg> out_queue;
    size_t out_bytes = 0;        // 仅 out_mu 下访问
    bool out_running = false;    // 仅 out_mu 下访问
    std::thread out_thread;
    std::thread::id out_thread_id{};

    ~HostGuest() {
        {
            std::lock_guard<std::mutex> lk(out_mu);
            out_running = false;
        }
        out_cv.notify_all();
        if (out_thread.joinable()) {
            // 若最后一个强引用恰好被发送线程自己释放，join 自己会 terminate，
            // 这种情况 detach 即可（线程即将从循环返回）。
            if (out_thread.get_id() == std::this_thread::get_id()) out_thread.detach();
            else out_thread.join();
        }
        if (server_key) EVP_PKEY_free(server_key);
    }
};

} // namespace tanhost
