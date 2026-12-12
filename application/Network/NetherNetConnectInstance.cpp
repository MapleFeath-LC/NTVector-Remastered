#include "NetherNetConnectInstance.h"
#include "ClientInstance.h"            // 自动保活埋点：NoteCommandSent（须完整类型）
#include "platform/PlatformThread.h"   // 跨平台线程优先级提升
#include <chrono>
#include <thread>
#ifdef _WIN32
#include <windows.h>
#endif

extern unsigned int MinecraftBedrockProtocolVersion;
NetherNetConnectInstance::NetherNetConnectInstance(
    std::string chain, std::string skindata,
    std::string host_nethernet_id, std::string from_nethernet_id,
    std::string md5_token_b64, std::string signaling_ip, int signaling_port,
    uint32_t user_id, std::string signaling_seed_b64, std::string signaling_ticket_b64,
    EVP_PKEY* ec_key, ClientInstance* instance)
    // 特殊 ctor：不用 ip/port，因为该路径不依赖 ip/port
    : ConnectInstance(std::move(chain), std::move(skindata), "", 0, ec_key, instance),
    m_host_nethernet_id(std::move(host_nethernet_id)),
    m_from_nethernet_id(std::move(from_nethernet_id)),
    m_md5_token_b64(std::move(md5_token_b64)),
    m_signaling_ip(std::move(signaling_ip)),
    m_signaling_port(signaling_port),
    m_user_id(user_id),
    m_signaling_seed_b64(std::move(signaling_seed_b64)),
    m_signaling_ticket_b64(std::move(signaling_ticket_b64))
{
}

NetherNetConnectInstance::~NetherNetConnectInstance() {
    Disconnect();
    // m_send_thread_nn 已 detach（joinable() 恒为 false），生命周期由线程体持有的
    // shared_from_this() 引用保证 —— 最后一个引用消失才析构本对象。
    // 不 join：join 会与 sending 线程的 GIL 获取形成 ABBA 死锁。
}

void NetherNetConnectInstance::Connect() {
    if (!m_is_disconnect) return;
    m_is_disconnect = false;
    // 每个会话一个代号：libdatachannel 的回调可能在上一个 ctx 被 shutdown 之后
    // 才投递，回调里先对比代号，避免旧会话的 open/close 改到新会话的状态。
    // fetch_add 返回旧值，+1 才是本会话代号（也是 m_session_id 的新值）。
    const uint64_t session = m_session_id.fetch_add(1, std::memory_order_acq_rel) + 1;
    // 新会话：清除上一次的失效标记，允许缓冲在 DC 打开前先接住登录链等早发包。
    m_send_lost.store(false, std::memory_order_release);
    // m_dc_opened 的写入点：onDataChannelOpen 置 true，onDataChannelClose 置 false，
    // Connect/Disconnect 两端也显式归零。重连时新 DC 尚未打开，若沿用上一次的 true，
    // SendThread 会跳过「等 DC 打开」直接往一个还没建立的通道写，前几个包静默丢弃；
    // 反之 DC 关闭后不复位，掉线期间每个 tick 的包都会被白算一次再丢弃（见 sendThread）。
    m_dc_opened.store(false, std::memory_order_release);

    // 重复 Connect 的保护：旧的 TanLobbyGameCtx 必须先 shutdown（停 keepalive 线程、
    // 4 个超时看门狗，并关闭 pc/dc）。只做赋值不会释放旧对象（sendThread 持着它的
    // shared_ptr），于是新旧会话并存且旧会话再也没人能停掉。
    if (m_nethernet_ctx) {
        LOG(LOG_WARN, "[NetherNet] Connect called while a previous ctx is still alive"
            " - shutting it down first");
        m_nethernet_ctx->shutdown();
        m_nethernet_ctx.reset();
    }

    m_nethernet_ctx = TanLobbyGameCtx::create(Params::disout);

    // 回调里改用 weak_ptr 而非裸 this：这两个回调由 libdatachannel 的线程触发，
    // 可能在本对象析构后仍在途（dc->close() 与已排队的回调之间没有同步保证）。
    // 裸 this 会解引用已析构对象；weak_ptr 失配时直接跳过。
    std::weak_ptr<NetherNetConnectInstance> weak_self = selfAs<NetherNetConnectInstance>();

    // 注册回调：DC 收到数据 -> 交给下面的 HandlePacket
    m_nethernet_ctx->setOnDataChannelMessage([weak_self](const std::vector<uint8_t>& data) {
        if (auto self = weak_self.lock()) {
            self->onDataChannelMessage(data);
        }
        });

    m_nethernet_ctx->setOnDataChannelOpen([weak_self, session]() {
        auto self = weak_self.lock();
        if (!self) return;
        if (self->m_session_id.load(std::memory_order_acquire) != session) return;
        LOG(LOG_NETWORK, "[NetherNet] DataChannel opened, ready to send");
        self->m_dc_opened = true;
        // 唤醒可能正在等待「DC 打开」的发送线程（CV 等待，替代旧的 2ms 轮询）
        self->m_dc_open_cv.notify_all();

        // 与 RakNet 路径的 ID_CONNECTION_REQUEST_ACCEPTED 一致的初始化
        RequestNetworkSettings r;
        r.ProtocolVersion = MinecraftBedrockProtocolVersion;
        self->WritePacket(r);
        });

    // DC 关闭后必须同步停发：原实现只在 Connect/Disconnect 复位 m_dc_opened，
    // DC 断开时发送线程仍以为可写，于是每个 tick 的 12 字节包都先压缩/签名/加密、
    // 再在 sendDataChannelMessage 里失败丢弃 —— 一次发送两条日志，掉线后持续刷屏。
    std::weak_ptr<TanLobbyGameCtx> weak_ctx = m_nethernet_ctx;
    m_nethernet_ctx->setOnDataChannelClose([weak_self, weak_ctx, session]() {
        auto self = weak_self.lock();
        if (!self) return;
        if (self->m_session_id.load(std::memory_order_acquire) != session) return;
        self->m_dc_opened.store(false, std::memory_order_release);
        self->m_send_lost.store(true, std::memory_order_release);
        self->m_dc_open_cv.notify_all();
        LOG(LOG_NETWORK, "[NetherNet] DataChannel closed, sending paused");
        // 与 PC State::Failed / DC onClosed 的掉线语义一致（handleConnectionLost 幂等：
        // shutdown 期间 m_closing 已置位时直接返回，不会重复上报）。
        if (auto ctx = weak_ctx.lock()) ctx->handleConnectionLost();
        });

    m_nethernet_ctx->startUp(
        m_host_nethernet_id, m_from_nethernet_id,
        m_md5_token_b64, m_signaling_ip, m_signaling_port, m_user_id,
        m_signaling_seed_b64, m_signaling_ticket_b64);

    // 启动发送线程前，把 ctx 与 self 各取一份引用交给线程体：
    //   self —— 保证对象在最后一个工作线程退出前不被析构（与父类同一契约）；
    //   ctx  —— 保证 Disconnect() 里 m_nethernet_ctx.reset() 之后，sendThread 手里的
    //           shared_ptr 仍指向有效对象。
    std::shared_ptr<TanLobbyGameCtx> ctx = m_nethernet_ctx;
    std::shared_ptr<NetherNetConnectInstance> self = selfAs<NetherNetConnectInstance>();
    m_send_thread_nn = std::thread([self, ctx]() { self->sendThread(ctx); });
    m_send_thread_nn.detach();
}

void NetherNetConnectInstance::Disconnect() {
    m_is_disconnect = true;
    // 作废当前会话的回调：shutdown() 期间 dc/pc 的关闭回调可能异步投递，
    // 加代次后旧回调不会再把状态写给下一次 Connect。
    m_session_id.fetch_add(1, std::memory_order_acq_rel);
    m_send_lost.store(true, std::memory_order_release);
    // 断链后 DC 已随 ctx->shutdown() 关闭，标记必须同步归零（否则下一次 Connect
    // 的发送线程会以为通道仍可用）。与 Connect() 入口的归零成对出现。
    m_dc_opened.store(false, std::memory_order_release);
    // 唤醒可能正阻塞在 waitForData 的发送线程（与父类 Disconnect 同语义）
    m_buffer.shutdown();
    // 唤醒可能正阻塞在「等 DC 打开」的发送线程（握手尚未完成就断开的路径）
    m_dc_open_cv.notify_all();
    if (m_nethernet_ctx) {
        m_nethernet_ctx->shutdown();   // 与 TanLobbyGameCtx 要求的清理动作一致
        m_nethernet_ctx.reset();
    }
}

// 这三个重载必须与 ConnectInstance::WritePacket 同语义：用带超时的 appendDataWithTimeout，
// 超时返回 -1 并告警。
// 裸 appendData 在内存高水位（默认 32MB）触发背压时会无限期等待；若调用方是持 GIL 的
// Python 线程，发送端跟不上就会永久冻结整个运行时。且恒返回 0 使重试/降级逻辑失效。
int NetherNetConnectInstance::WritePacket(PacketBase& Packet) {
    // 自动保活埋点：与 RakNet 路径的 ConnectInstance::WritePacket(PacketBase&) 同口径
    // （命令包 77/78/140 计数，见 ClientInstance::NoteCommandSent）。
    switch (Packet.ID()) {
    case IDSettingsCommand:
    case IDCommandRequest:
    case IDCommandBlockUpdate:
        if (ClientInstance* ci = getClientInstance()) ci->NoteCommandSent();
        break;
    default:
        break;
    }
    // 会话已失效：连序列化都省掉（包发不出去，返回 -1 让上层走掉线/重连）。
    if (m_send_lost.load(std::memory_order_acquire)) return -1;
    std::vector<uint8_t> data = Packet.Serializ();
    noteUrgentPacket(Packet.ID());
    return m_buffer.appendDataWithTimeout(data, std::chrono::milliseconds(500)) ? 0 : -1;
}

int NetherNetConnectInstance::WritePacket(const std::string& Packet) {
    if (m_send_lost.load(std::memory_order_acquire)) return -1;
    return m_buffer.appendDataWithTimeout(
        reinterpret_cast<const uint8_t*>(Packet.data()), Packet.size(),
        std::chrono::milliseconds(500)) ? 0 : -1;
}

int NetherNetConnectInstance::WritePacket(const std::vector<uint8_t>& Packet) {
    if (m_send_lost.load(std::memory_order_acquire)) return -1;
    return m_buffer.appendDataWithTimeout(Packet, std::chrono::milliseconds(500)) ? 0 : -1;
}

int NetherNetConnectInstance::WriteFramedBatch(const uint8_t* framed, size_t size, uint32_t commands) {
    // 会话已失效：立即拒绝，语义与上面三个 WritePacket 一致（见 m_send_lost 的说明）。
    if (m_send_lost.load(std::memory_order_acquire)) return -1;
    // 其余（基类的传输层判据 / 自动保活记账 / 一次入队）与 RakNet 路径完全相同。
    return ConnectInstance::WriteFramedBatch(framed, size, commands);
}

void NetherNetConnectInstance::sendThread(std::shared_ptr<TanLobbyGameCtx> ctx) {
    platform::RaiseCurrentThreadPriority();
    std::vector<uint8_t> data;
    // 预分配到「单块上限 + 余量」，与 RakNet 侧 SendPacket 一致：data 在签名后还要追加
    // 8 字节 hash，容量不足会让每块多走一次「分配 -> memcpy -> 释放」。
    // （签名已改为分段流式哈希，不需要额外的中转缓冲。）
    constexpr size_t kMaxSendBlock = 256 * 1024;
    constexpr size_t kSendReserve = kMaxSendBlock + 1024 * 1024;
    // 合批窗口：与 ConnectInstance::SendPacket 同一口径 —— 取数前让出 1ms，
    // 让同一批小包（如插件每秒上千条 SettingsCommand）聚成一个 data channel 消息，
    // 避免每条命令各走一遍压缩/签名/加密。积压超过 64KB 或存在实时包时跳过。
    constexpr int    kCoalesceWindowMs = 1;
    // 自适应合批：只有「上一批刚发完」的突发期内才真的等这 1ms。空闲后的第一包
    // 直接发出，不再无意义多等 1ms；连续下发仍落在同一个窗口里。
    constexpr int    kCoalesceBurstGapMs = 8;
    constexpr size_t kCoalesceMaxBytes = 64 * 1024;
    data.reserve(kSendReserve);
    // 压缩输出目标：跨块复用，稳态零分配（见下方 CompressInto 说明）。
    std::vector<uint8_t> compressed;
    compressed.reserve(kSendReserve);
    // 上一批实际取数时刻（自适应合批判据）。只有发送线程读写，无锁。
    auto lastFlushAt = std::chrono::steady_clock::time_point{};
    // 批量取包的外层容器跨圈复用，稳态下不再每批一次堆分配。
    std::vector<BufferChunk> chunks;
    chunks.reserve(64);

    // 发送失败诊断限流：掉线后逐 tick 的小包不再每次两条日志。
    // 5 秒最多一行，期间被压掉的次数在下一行合并报出（与移动预测日志同口径）。
    auto lastDropLog = std::chrono::steady_clock::time_point{};
    unsigned dropSuppressed = 0;
    auto logDrop = [&](size_t bytes, bool notOpen) {
        const auto now = std::chrono::steady_clock::now();
        const bool windowElapsed = lastDropLog.time_since_epoch().count() == 0 ||
            now - lastDropLog >= std::chrono::seconds(5);
        if (!windowElapsed) {
            ++dropSuppressed;
            return;
        }
        const char* what = notOpen ? "DataChannel not open"
                                   : "sendDataChannelMessage failed";
        if (dropSuppressed > 0) {
            LOG(LOG_NETWORK, "[NetherNet] ", what, ", ", bytes,
                " bytes dropped (", dropSuppressed, " more drops suppressed)");
            dropSuppressed = 0;
        }
        else {
            LOG(LOG_NETWORK, "[NetherNet] ", what, ", ", bytes, " bytes dropped");
        }
        lastDropLog = now;
    };

    while (!m_is_disconnect) {
        // 会话已判定失联：发送线程退出（Connect 会重新拉起线程），不再空转等 DC。
        if (m_send_lost.load(std::memory_order_acquire)) break;
        if (!m_dc_opened) {
            // DataChannel 尚未打开（WebRTC 握手阶段）。2ms 内用条件变量等待
            // DC open 事件：DC 打开时 onDataChannelOpen 回调会 notify_all()，
            // 本线程被即时唤醒（而非白等 2ms），握手阶段尾部延迟从最坏 2ms
            // 降为回调触发的时间。超时后自动回落继续轮询，进服路径不受影响。
            std::unique_lock<std::mutex> lk(m_dc_open_mutex);
            m_dc_open_cv.wait_for(lk, std::chrono::milliseconds(2), [this] {
                return m_dc_opened.load(std::memory_order_acquire)
                    || m_is_disconnect.load(std::memory_order_acquire)
                    || m_send_lost.load(std::memory_order_acquire);
            });
            if (m_is_disconnect.load(std::memory_order_acquire)) break;
            if (m_send_lost.load(std::memory_order_acquire)) break;
            continue;
        }
        m_buffer.waitForData(std::chrono::milliseconds(16));
        if (m_is_disconnect) break;
        if (!m_dc_opened) continue;

        // 合批窗口：见上方常量说明。只有突发期内才等 1ms，空闲后的第一包直接发。
        const size_t pending = m_buffer.currentSize();
        // 实时包（命令/攻击/交互/移动）在等：跳过合批窗口，立刻取数发送。
        if (pending > 0 && pending < kCoalesceMaxBytes && !consumeUrgent()) {
            const auto now = std::chrono::steady_clock::now();
            const bool inBurst = lastFlushAt.time_since_epoch().count() != 0
                && now - lastFlushAt <= std::chrono::milliseconds(kCoalesceBurstGapMs);
            if (inBurst) {
                std::this_thread::sleep_for(std::chrono::milliseconds(kCoalesceWindowMs));
                if (m_is_disconnect) break;
                if (!m_dc_opened) continue;
            }
        }

        // 批量取空就绪队列，按块上限切分后压缩/加密/发送，摊薄单圈开销
        m_buffer.takeAll(chunks);
        if (chunks.empty()) continue;
        lastFlushAt = std::chrono::steady_clock::now();

        // 单条 data channel 消息的块上限：过大的消息会触发 WebRTC/SCTP 层分片与重传放大。
        // 块边界与段边界对齐，帧格式（varint 长度前缀）不受影响。

        auto flushBlock = [&]() -> bool {
            // 快查 DC：已经关闭就直接丢块，不再做压缩/签名/加密。
            // 原实现要等 sendDataChannelMessage 返回 false 才知道通道没了，
            // 掉线后每个 tick 都白算一遍密码学流水线，并各打一条日志刷屏。
            if (!ctx) return false;
            if (!ctx->isDataChannelOpen()) {
                m_dc_opened.store(false, std::memory_order_release);
                m_send_lost.store(true, std::memory_order_release);
                logDrop(data.size(), true);
                ctx->handleConnectionLost();
                return false;
            }
            try {
                if (is_networksetting.load(std::memory_order_acquire)) {
                    // 压缩进复用缓冲，避免为返回值新建 vector、也避免
                    // 移动赋值把 data 的 capacity 换成压缩结果的 capacity
                    // （那会让下一轮 insert 重新扩容）。详见 ConnectInstance::SendPacket。
                    compressed.clear();
                    if (m_algorithm->CompressInto(data, compressed)) {
                        // 交换代替逐字节拷回（两个缓冲容量都预分配到 kSendReserve），
                        // 省掉一次与载荷等长的 memcpy，语义不变。
                        data.swap(compressed);
                        compressed.clear();
                        if (data.capacity() < kSendReserve) {
                            data.reserve(kSendReserve);
                        }
                    }
                    // 压缩失败则原样发送，避免静默丢块
                }

                if (is_servertoclient.load(std::memory_order_acquire)) {
                    // 零拷贝签名（与 RakNet 侧同口径）：三段直接流式哈希，
                    // 省掉把整个载荷复制进 buf 的一次与载荷等长的 memcpy。
                    const uint8_t* sign = computeGcmSignInto(data.data(), data.size(), SESSING_KEY,
                                                             m_sendnum.load(std::memory_order_relaxed));
                    // 失败时 hash 未被写入（栈上未初始化内存）：若照旧追加并加密发送，
                    // 服务端 GCM 验签必失败。此时 m_sendnum 未推进、SendKey 未加密，
                    // 发送管线状态未变，丢弃本块不会造成计数器失步（与 RakNet 侧同口径）。
                    if (!sign) {
                        LOG(LOG_ERROR, "[NetherNet] sendThread: GCM sign failed (SHA256), dropping block of ",
                            data.size(), " bytes");
                        return false;
                    }
                    m_sendnum.fetch_add(1, std::memory_order_relaxed);
                    data.insert(data.end(), sign, sign + 8);
                    // S60（NetherNet 侧同口径）：加密失败不能发出「明文 + 签名」，
                    // 丢弃本块并结束本次发送。
                    if (!SendKey->encrypt(data)) {
                        LOG(LOG_ERROR, "[NetherNet] sendThread: AES-GCM encrypt failed, dropping block of ",
                            data.size(), " bytes (counter=", m_sendnum.load(std::memory_order_relaxed), ")");
                        // m_sendnum 已经在上面 fetch_add 前进、GCM 密钥流也已推进，
                        // 这里只丢块继续发，后续每个包都必然验签失败 —— 表现为持续
                        // 静默丢包直到超时，而不是明确的掉线。与下面 sendDataChannelMessage
                        // 失败路径同口径：交给 handleConnectionLost（内部幂等去重）。
                        m_send_lost.store(true, std::memory_order_release);
                        if (ctx) ctx->handleConnectionLost();
                        return false;
                    }
                }

                // NetherNet 成帧（1 字节「剩余段数」计数器 + 必要的分段）由传输层
                // （TanLobbyGameCtx::sendDataChannelMessage）负责，这里交整条消息即可。
                // 用线程体自带的那份 ctx 引用，而不是 m_nethernet_ctx：
                // Disconnect() 可能在另一线程 reset() 成员，成员读取是数据竞争。
                if (!ctx->sendDataChannelMessage(data)) {
                    // 走到这里说明快查之后 DC 才关闭，或消息超过 255 段上限 / send 抛异常。
                    m_send_lost.store(true, std::memory_order_release);
                    logDrop(data.size(), false);
                    // 此时加密计数器(m_sendnum)与 GCM 密钥流已经前进，若只丢包继续
                    // 发送，后续包与服务端状态持续失步。与 PC State::Failed /
                    // DC onClosed 的掉线回调同一语义：交由 handleConnectionLost
                    // （内部幂等去重），上层收到 on_nethernet_disconnected 后断线。
                    ctx->handleConnectionLost();
                    return false;
                }
                return true;
            }
            catch (const std::exception& e) {
                LOG(LOG_ERROR, "NetherNet sendThread exception: ", e.what());
            }
            catch (...) {
                LOG(LOG_ERROR, "NetherNet sendThread unknown exception");
            }
            return false;
        };

        if (data.capacity() < kSendReserve) {
            data.reserve(kSendReserve);
        }
        bool keepFlushing = true;
        data.clear();
        for (const auto& c : chunks) {
            if (c->empty()) continue;
            data.insert(data.end(), c->begin(), c->end());
            if (data.size() >= kMaxSendBlock) {
                if (!flushBlock()) {
                    keepFlushing = false;
                    break;
                }
                data.clear();
            }
        }
        if (keepFlushing && !data.empty()) {
            flushBlock();
        }
    }
}

void NetherNetConnectInstance::onDataChannelMessage(const std::vector<uint8_t>& data) {
    if (data.empty()) return;

    // NetherNet 的「剩余段数」计数器已由传输层（TanLobbyGameCtx::onMessage）消费，
    // 分片也已重组完毕，因此这里拿到的是**完整载荷**，直接交给 HandlePacket。
    HandlePacket(const_cast<uint8_t*>(data.data()), data.size());
}