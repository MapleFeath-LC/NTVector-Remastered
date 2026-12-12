#include "ConnectInstance.h"
#include "ClientInstance.h"
#include "RakPeer.h"
#include "NeoLib.h"
#include "ActorDataStore.h"
#include "BlockDataStore.h"
#include "EntityStateStore.h"
#include "StructureRequestManager.h"
#include "SubChunkClient.h"            // AbortWaits：断线叫醒等子区块回包的线程
#include "ServerPacketTrace.h"         // 入站包全量记录（server_packets.log）
#include "Packets/PacketViolationWarning.h"   // 156：服务端主动告警（bad_packet 的唯一解释）
#include "engine_wrapper.h"
#include "Core/PluginManager.h"        // 断线停机：通知 + 3 秒后强制终止插件线程
#include "PyProtocolReplay.h"          // ReplayPythonProtocolEvents（建连重放 Python 协议监听）
#include "platform/PlatformThread.h"   // 跨平台线程/进程优先级 + 定时器分辨率
#include "StartupParams.h"             // S30：Params::RequestExit（工作线程不直接 exit）
#include "Core/TimeUtils.h"            // NowMs()：全工程唯一的单调时钟实现
#include <atomic>
#include <chrono>
#include <thread>
#include <fstream>
#ifdef _WIN32
#include <windows.h>
#include <mmsystem.h>
#endif

extern unsigned int MinecraftBedrockProtocolVersion;

// 突发判定窗口：距上次成功取包小于此值即认为「同一批 datagram 还在到达中」，
static constexpr int kBurstWindowMs = 5;
ConnectInstance::ConnectInstance(std::string chain, std::string skindata, std::string ip, int port, EVP_PKEY* ec_key, ClientInstance* Instance) : chain(std::move(chain)),
    skindata(std::move(skindata)),
    ip(std::move(ip)),
    port(port),
    EC_KEY(ec_key),
    m_instance(Instance),
    m_callback(std::make_unique<SocketCallback>(this)),
    m_event_wrapper(std::make_unique<PythonWrapperCallback>()),
    peer(nullptr),
    m_is_disconnect(true),
    m_sendnum(0),
    m_recvnum(0)
{
    // 把 Python 侧登记过的协议监听（engine.register_protocol_event 等）重挂到本连接。
    // 必须在构造里做：监听挂在**具体 ConnectInstance 实例**上，重连会换新实例，
    ReplayPythonProtocolEvents(this);
}

// 析构时机：两个工作线程都已退出（它们各持一份 shared_from_this() 引用，
// 引用归零才会走到这里）。因此下面的 peer 释放与成员访问都不再与线程并发。
ConnectInstance::~ConnectInstance() {
    Disconnect();
    // 提升的进程级定时器分辨率。不配对会让整个进程（含 RakNet 内部线程、Python 运行时）
    // 长期停留在 1ms 分辨率上，抬高空闲功耗；对纯空闲场景尤为明显。
    // （POSIX 侧两者都是 no-op，见 platform/PlatformThread.h。）
    if (m_timer_period_raised.exchange(false)) {
        platform::RestoreTimerResolution();
    }
    // peer 归本对象独占（ThreadHandle 内 new，见 Connect()），
    // 且此刻两个工作线程都已结束，这里释放不存在与 peer->Send 的竞态。
    if (peer) {
        peer->Shutdown(300);
        delete peer;
        peer = nullptr;
    }
    // m_recv_thread / m_send_thread 已 detach，joinable() 恒为 false；
    // 这里不再保留 join（见头文件的线程生命周期契约说明）。
}

void ConnectInstance::Disconnect() {
    m_is_disconnect = true;
    // （第 83/84 轮移除 Omega 连接/生命周期族与拉式事件队列 —— 断线判定统一由
    // 唤醒可能阻塞在 waitForData 的发送线程，使其立刻退出（否则要等 16ms 超时），
    m_buffer.shutdown();
}

// 传输层丢失的统一处理（接收线程独占调用）。
// 对标 NetherNet 路径 TanLobbyGameCtx::handleConnectionLost 的「有报告、有
// 退出、只一次」语义；清理项口径同 CallbackManager::onDisconnect。
void ConnectInstance::OnTransportLost(const char* reason) {
    // 幂等守卫：三个掉线分支 + 并发的用户态 Disconnect() 只处理一次。
    if (m_transport_lost.exchange(true, std::memory_order_acq_rel)) return;

    LOG(LOG_ERROR, "[Connect] transport lost: ", reason);

    ClientInstance* inst = m_instance.load(std::memory_order_acquire);
    // 0 = 连接从未被接受（ATTEMPT_FAILED 路径）。
    const bool wasConnected = m_connectedAtMs.load(std::memory_order_acquire) != 0;

    // ① 连接丢失回调（新版调用方注册：锁外执行，异常不外抛，无注册者为空操作）。
    m_callback->fireLostConnectCallback(reason);

    // ② 本会话服务端状态全部失效。传输层静默死亡时 Disconnect(5) 的应用层回调
    BlockDataStore::Clear();
    EntityStateStore::Clear();
    ActorDataStore::Clear();
    StructureRequestManager::ClearPending();
    // ②′ 叫醒还在等子区块回包的线程：RequestBlocks 默认 6000ms × 3 次重试，
    //     链路已经死了还陪跑就是卡 18 秒。这里只中止等待，数据由随后的
    //     ClientInstance 清理路径统一清空（ClearBlockCache 也会再 Abort 一次，幂等）。
    SubChunkClient::AbortWaits();

    // ③ 补发 on_disconnect 应用事件（异步派发），插件不必等超时即可感知掉线。
    // Disconnect(5) 路径尚未发过同一事件 —— 正常关服顺序是「先收 5，随后
    if (wasConnected && (!inst || !inst->isDisconnected())) {
        PythonEventEngine pyengine;
        pyengine.trigger("on_disconnect", std::string(reason));
        // 与 CallbackManager::onDisconnect 走同一条停机路径：先通知，3 秒后强杀残留线程。
        PluginManager::NotifyAndForceStopPlugins(std::string("transport-lost: ") + reason);
    }

    // ④ （第 83/84 轮移除 Omega 连接/生命周期族与拉式事件队列 —— on_disconnect 已在上方触发）

    // ⑤ 宿主停止驱动本连接：BaseTick 在循环顶检查标志，置位后本 tick 内退出。
    if (inst) inst->markDisconnected();

    // ⑥ 本侧两个工作线程退出：置标志 + 发送缓冲停机（唤醒卡在背压 wait_for 的
    //    WritePacket，最长 500ms）。随后接收循环在下一轮顶部检查退出，
    //    不再以 1ms 节拍永久空转。
    m_is_disconnect.store(true, std::memory_order_release);
    m_buffer.shutdown();
}

// 网络链路检查：把「本客户端 <-> 当前所连服务端」的链路质量读成一份报告。
linkstats::Report ConnectInstance::sampleLinkReport() {
    linkstats::Report r;
    r.platform = linkstats::PlatformName();

    // 这两项与是否连接无关：未连接时它们用来回答「写入侧是不是在积压」。
    // m_sendnum 由发送线程写、这里在接收线程读 ⇒ 二者是 std::atomic，做宽松读，
    // 拿到一个可能偏旧但不会撕裂的值即可（诊断量，不需要精确同步）。
    r.sample.packetsSent = m_sendnum.load(std::memory_order_relaxed);
    r.sample.packetsReceived = m_recvnum.load(std::memory_order_relaxed);
    const PacketBuffer::BufferStats buf = m_buffer.getStats();
    r.sample.localQueuedBytes = static_cast<uint64_t>(buf.size);
    r.sample.localQueuedSegments = static_cast<uint64_t>(buf.queuedSegments);
    r.sample.localBackpressureTimeouts = static_cast<uint64_t>(buf.backpressureTimeouts);

    if (!peer || m_is_disconnect) {
        r.state = "not_connected";
        r.ok = true;
        return r;
    }
    // 的写入方也正是接收线程 —— 为与发送线程的读侧统一口径，这里也走锁内快照。
    const SLNet::SystemAddress addr = addressSnapshot();
    if (addr == SLNet::UNASSIGNED_SYSTEM_ADDRESS) {
        r.state = "not_connected";
        r.error = "RakNet 已启动但尚未收到 ID_CONNECTION_REQUEST_ACCEPTED";
        return r;
    }

    r.state = "connected";
    r.target = addr.ToString(true);   // host:port

    // ---- 往返延迟（-1 = 尚无样本：对端刚连上、或 ping 还没回来）----
    r.sample.rttLastMs = peer->GetLastPing(addr);
    r.sample.rttAvgMs = peer->GetAveragePing(addr);
    r.sample.rttLowestMs = peer->GetLowestPing(addr);

    // ---- 线路统计 ----
    // ⚠ 必须传入自己的对象：GetStatistics(addr, rns=nullptr) 会写进一个**函数内
    //   static** 的 RakNetStatistics（RakPeer.cpp:3052），多线程并发调用即互相破坏。
    SLNet::RakNetStatistics stats{};
    if (peer->GetStatistics(addr, &stats) == nullptr) {
        // 远端可能刚断开。延迟字段仍有值，返回部分结果比整份清空更有用。
        r.error = "SLikeNet 未返回统计（对端可能刚断开）";
    } else {
        const uint64_t* const v = stats.valueOverLastSecond;
        r.sample.upPayloadBps = v[SLNet::USER_MESSAGE_BYTES_SENT];
        r.sample.downPayloadBps = v[SLNet::USER_MESSAGE_BYTES_RECEIVED_PROCESSED];
        r.sample.upWireBps = v[SLNet::ACTUAL_BYTES_SENT];
        r.sample.downWireBps = v[SLNet::ACTUAL_BYTES_RECEIVED];
        r.sample.resentBps = v[SLNet::USER_MESSAGE_BYTES_RESENT];

        r.sample.lossLastSecond = stats.packetlossLastSecond;
        r.sample.lossTotal = stats.packetlossTotal;

        // 发送缓冲按优先级分档计数，报告只要总量。
        double inSend = 0.0;
        for (int i = 0; i < NUMBER_OF_PRIORITIES; ++i) {
            inSend += stats.bytesInSendBuffer[i];
        }
        r.sample.bytesInSendBuffer = inSend;
        r.sample.bytesInResendBuffer = stats.bytesInResendBuffer;
        r.sample.messagesInResendBuffer = stats.messagesInResendBuffer;
        r.sample.limitedByCongestionControl = stats.isLimitedByCongestionControl;
        r.sample.bpsLimitByCongestionControl = stats.BPSLimitByCongestionControl;
        r.sample.limitedByOutgoingBandwidthLimit = stats.isLimitedByOutgoingBandwidthLimit;
        r.sample.bpsLimitByOutgoingBandwidthLimit = stats.BPSLimitByOutgoingBandwidthLimit;
    }

    // 会话时长用本侧记的时刻算：不依赖 SLikeNet 的时基，也不受对端时钟影响。
    const int64_t sinceMs = m_connectedAtMs.load(std::memory_order_relaxed);
    if (sinceMs > 0) {
        const int64_t nowMs = timeutil::NowMs();
        if (nowMs > sinceMs) {
            r.sample.uptimeSec = static_cast<double>(nowMs - sinceMs) / 1000.0;
        }
    }

    r.sample.connected = true;
    r.ok = r.error.empty();
    return r;
}

linkstats::Report ConnectInstance::getLinkReport() const {
    linkstats::Report r;
    {
        std::lock_guard<std::mutex> lk(m_linkMutex);
        r = m_linkReport;
    }
    // 接收线程还没跑过第一轮采样时的兜底（对象刚构造 / 刚 Connect）。
    if (r.platform.empty()) r.platform = linkstats::PlatformName();
    if (r.state.empty()) {
        r.state = "not_connected";
        r.ok = true;
    }
    return r;
}

void ConnectInstance::SendPacket()
{
    platform::RaiseCurrentThreadPriority();
    // 复用上层缓冲，避免每批重新分配
    std::vector<uint8_t> data;
    // 一次性预分配到「单块上限 + 会话密钥余量」：data 在签名为其追加 8 字节 hash 后
    // 仍是同一块缓冲（签名已改为分段流式哈希，不再需要 buf 中转），容量不足会导致
    // 每块一次「分配 -> memcpy -> 释放」。
    constexpr size_t kMaxSendBlock = 256 * 1024;
    constexpr size_t kSendReserve = kMaxSendBlock + 1024 * 1024;   // 块上限 + 头部余量
    // 合批窗口（见下方说明）：取数前让出 1ms，把同一批小包聚成一个数据报。
    constexpr int    kCoalesceWindowMs = 1;
    // 自适应合批：只有「上一批刚发完」的突发期内才真的等这 1ms。
    // 空闲后的第一包（20 TPS 的 TickSync、单条命令）直接发出，不再无意义多等 1ms；
    // 插件连续下发（间隔通常 < 1ms）仍落在同一个窗口里，合批收益不变。
    constexpr int    kCoalesceBurstGapMs = 8;
    // 只有「积压不大」时才合批：区块数据/大结构已成型就立刻发，不额外加延迟。
    constexpr size_t kCoalesceMaxBytes = 64 * 1024;
    data.reserve(kSendReserve);
    // 压缩输出目标：同样避免每块重新分配。is_networksetting 关闭时不用。
    std::vector<uint8_t> compressed;
    compressed.reserve(kSendReserve);
    // 发送帧拼装器：header + data。提到循环外复用其底层缓冲
    // （原实现在每块内构造，见下方 flushBlock 中的说明）。
    BinaryWriter br2(kSendReserve);
    // 上一批实际取数时刻（自适应合批判据）。只有发送线程读写，无锁。
    auto lastFlushAt = std::chrono::steady_clock::time_point{};
    // 批量取包的外层容器跨圈复用，稳态下不再每批一次堆分配。
    std::vector<BufferChunk> chunks;
    chunks.reserve(64);

    while (true) {
        if (m_is_disconnect)
            break;
        // 等待数据到达或最多等 16ms（保持与原 sleep_for 相同的 disconnect 检查频率）
        // 有数据时立即返回，无数据时不会空等满 16ms
        m_buffer.waitForData(std::chrono::milliseconds(16));
        if (m_is_disconnect)
            break;

        // ---- 合批窗口：把「同一批小包」聚成一个数据报 ----
        const size_t pending = m_buffer.currentSize();
        // 实时包（命令/攻击/交互/移动）在等：跳过合批窗口，立刻取数发送。
        if (pending > 0 && pending < kCoalesceMaxBytes && !consumeUrgent()) {
            const auto now = std::chrono::steady_clock::now();
            const bool inBurst = lastFlushAt.time_since_epoch().count() != 0
                && now - lastFlushAt <= std::chrono::milliseconds(kCoalesceBurstGapMs);
            if (inBurst) {
                std::this_thread::sleep_for(std::chrono::milliseconds(kCoalesceWindowMs));
                if (m_is_disconnect)
                    break;
            }
        }

        // ---- 批量取出：一次拿走就绪队列中的全部段 ----
        // 一次取空队列，把单圈「压缩+加密+发送」开销摊到一批包上。
        m_buffer.takeAll(chunks);
        if (chunks.empty()) continue;
        lastFlushAt = std::chrono::steady_clock::now();

        // 单次 Send 的块上限：过大的单块会触发 RakNet 海量分片，任一分片丢失都拖累整块重传。
        // 块边界与段边界对齐，帧格式（varint 长度前缀）不受影响；超限的单段保持完整发送。

        // 对当前 data 内容走完整「压缩 → 签名 → 加密 → 发送」一圈
        auto flushBlock = [&]() {
            try {
                if (is_networksetting.load(std::memory_order_acquire)) {
                    // 压缩进复用的 compressed 缓冲：CompressInto 跨块复用容量，避免 Compress
                    // ⚠ data 的**收拢**（clear + 逐段 insert）由外层块循环统一负责，这里不再
                    compressed.clear();
                    if (data.empty()) return;
                    if (m_algorithm->CompressInto(data, compressed)) {
                        // 与「逐字节拷回 data」语义等价，但省掉一次与载荷等长的 memcpy：
                        // 两个缓冲都已预分配到 kSendReserve，交换后 data 直接接管压缩结果，
                        // 容量不变，下一轮 insert 仍不会重新分配。
                        data.swap(compressed);
                        compressed.clear();
                        if (data.capacity() < kSendReserve) {
                            data.reserve(kSendReserve);
                        }
                    }
                    // 压缩失败时保留原始 data 继续发送：
                    // 原实现失败会得到空 vector，等于把这一块静默丢掉。
                    // 不压缩地发出去至少让服务端收到，语义上更安全。
                }
                if (is_servertoclient.load(std::memory_order_acquire)) {
                    // 零拷贝签名：SHA256 输入由「小端序号 + 载荷 + 会话密钥」三段直接流式
                    const uint8_t* sign = computeGcmSignInto(data.data(), data.size(), SESSING_KEY,
                                                             m_sendnum.load(std::memory_order_relaxed));
                    if (!sign) {
                        LOG(LOG_ERROR, "SendPacket: GCM sign failed (SHA256), dropping block of ",
                            data.size(), " bytes");
                        return;
                    }
                    m_sendnum.fetch_add(1, std::memory_order_relaxed);
                    data.insert(data.end(), sign, sign + 8);
                    // 加密后缀 8 字节（hash 内容）之后整体仍在 data 内；sign 指向的
                    if (!SendKey->encrypt(data)) {
                        LOG(LOG_ERROR, "SendPacket: AES-GCM encrypt failed, dropping block of ",
                            data.size(), " bytes and closing connection (counter=",
                            m_sendnum.load(std::memory_order_relaxed), ")");
                        OnTransportLost("send failed: AES-GCM encrypt failed");
                        return;
                    }
                }
                // 复用 br2 的底层缓冲（提到循环外）：避免每块都 new[] 一块再 delete[]，
                // 而它只是把 header 和 data 拼成连续内存喂给 peer->Send()。
                br2.clear();
                if (br2.capacity() < data.size() + 1) {
                    br2.reserve(data.size() + 1);
                }
                br2.Write(&header, 1);
                br2.Write(data.data(), data.size());

                // 诊断日志：检查连接状态和发送结果
                // 注意：peer->Send() 返回值是消息ID（receipt number），非字节数
                const SLNet::SystemAddress addr = addressSnapshot();
                if (addr == SLNet::UNASSIGNED_SYSTEM_ADDRESS) {
                    LOG(LOG_WARN, "SendPacket: skipping send - address not set yet");
                } else {
                    // 用 RELIABLE_ORDERED 而非 UNRELIABLE：后者无 ack，娱乐模式的网卡节能
                    // 可能导致 UDP 丢包，服务端收不到命令。
                    uint32_t msgId = peer->Send(
                        (const char*)br2.data(),
                        (int)br2.size(),
                        MEDIUM_PRIORITY,
                        RELIABLE_ORDERED,
                        0,
                        addr,
                        false
                    );
                    if (msgId == 0) {
                        LOG(LOG_ERROR, "SendPacket: peer->Send returned 0 (FAILED)",
                            " - encrypt already advanced OpenSSL state, m_sendnum=",
                            m_sendnum.load(std::memory_order_relaxed),
                            " - subsequent packets will be undecryptable by server (state desync)");
                        // RakNet Send 返回 0 只发生在永久条件（peer 已停机 / 远端不在
                        OnTransportLost("send failed: peer->Send returned 0");
                        return;
                    }
                }
            }
            catch (const std::exception& e) {
                LOG(LOG_ERROR, "SendPacket exception: ", e.what());
            }
            catch (...) {
                LOG(LOG_ERROR, "SendPacket unknown exception");
            }
        };

        // 按段拼进 data，达到块上限即发送；压缩/加密/发送期间不占缓冲区锁。
        // reserve 已在循环外一次性完成（kSendReserve），此处仅兜底。
        if (data.capacity() < kSendReserve) {
            data.reserve(kSendReserve);
        }
        data.clear();
        for (const auto& c : chunks) {
            if (c->empty()) continue;
            data.insert(data.end(), c->begin(), c->end());
            if (data.size() >= kMaxSendBlock) {
                flushBlock();
                data.clear();
            }
        }
        if (!data.empty()) {
            flushBlock();
        }
    }
}

void ConnectInstance::ThreadHandle() {
    // + SetPriorityClass(HIGH_PRIORITY_CLASS)。后者不可省：Windows 的线程优先级是
    // **相对进程优先级类**的，娱乐模式会节流 NORMAL_PRIORITY_CLASS 进程的所有线程，
    // 不提升进程类时线程级优先级不生效。POSIX 侧为 best-effort，见 PlatformThread.h。
    platform::RaiseCurrentThreadPriority();
    platform::RaiseProcessPriority();

    // 创建套接字描述符
    SLNet::SocketDescriptor sd;

    // 启动客户端。末参 threadPriority 只在 Windows 的 RakNet 实现里有意义
    // （THREAD_PRIORITY_* 是 Windows SDK 常量，非 Windows 上未定义），
    // 非 Windows 传 0 让 RakNet 走默认优先级。
#ifdef _WIN32
    constexpr int kPeerThreadPriority = THREAD_PRIORITY_ABOVE_NORMAL;
#else
    constexpr int kPeerThreadPriority = 0;
#endif
    // 返回值必须判定：Startup 失败（端口被占/套接字创建失败/内存不足）时 peer 内部
    const SLNet::StartupResult startup_res = peer->Startup(1, &sd, 1, kPeerThreadPriority);
    if (startup_res != SLNet::RAKNET_STARTED) {
        LOG(LOG_ERROR, "Connect: peer->Startup failed, result=", (int)startup_res,
            " - abandoning connection attempt");
        m_is_disconnect = true;
        m_buffer.shutdown();
        return;
    }

    // 开启周期性 RTT 测量。⚠ 这不是一行「无损」的设置：
    peer->SetOccasionalPing(true);

    // 在连接握手之前设置较长的超时时间（30秒）
    // 娱乐模式下 RakNet 内部线程可能被节流，默认超时太短会导致 ID_CONNECTION_ATTEMPT_FAILED
    peer->SetTimeoutTime(30000, SLNet::UNASSIGNED_SYSTEM_ADDRESS);

    // 连接到服务器
    //std::cout << "Connecting to server..." << std::endl;
    SLNet::ConnectionAttemptResult res =
        peer->Connect(ip.data(), static_cast<unsigned short>(port), 0, 0);

    if (res != SLNet::CONNECTION_ATTEMPT_STARTED)
    {
        LOG(LOG_ERROR, "Connect: peer->Connect failed, result=", (int)res,
            " - abandoning connection attempt");
        // 失败路径必须置位退出标志：否则 peer 永久泄漏（发送线程仍在对它 Send），
        // 且 m_is_disconnect 保持 false -> 发送线程永不退出。
        // peer 的释放在析构函数里（此刻发送线程可能仍在循环内，立即 delete 会与 Send 互删）。
        m_is_disconnect = true;
        m_buffer.shutdown();
        return;
    }

    LOG(LOG_INFO, "Connect: RakNet started, waiting for ID_CONNECTION_REQUEST_ACCEPTED...");

    SLNet::Packet* packet;
    // 最近一次成功取到包的时刻：自旋**只在突发期内进行**（理由见下）。
    // 初始化成「已经空闲了很久」，使首个数据包前不做无谓自旋。
    auto lastPacketAt = std::chrono::steady_clock::now()
                      - std::chrono::milliseconds(kBurstWindowMs + 1);
    // 链路快照（见下方循环体内的说明）的采样与打印节拍。
    auto lastLinkSampleAt = std::chrono::steady_clock::now();
    auto lastLinkPrintAt = lastLinkSampleAt;
    // 处理收到的数据包
    for (packet = peer->Receive(); true; peer->DeallocatePacket(packet), packet = peer->Receive())
    {
        if (m_is_disconnect)
            break;

        // ---- 网络链路检查：约每秒刷新一次快照 ----
        {
            const auto now = std::chrono::steady_clock::now();
            if (now - lastLinkSampleAt >= std::chrono::seconds(1)) {
                lastLinkSampleAt = now;
                const linkstats::Report rep = sampleLinkReport();
                {
                    std::lock_guard<std::mutex> lk(m_linkMutex);
                    m_linkReport = rep;
                }
                // --netcheck[=秒]：按用户指定节拍把报告写进日志。默认关闭
                // （Params::netCheckIntervalSec == 0 时上面那次快照刷新仍然发生，
                //   Python 侧的 tools.net_snapshot() 随时可读）。
                const int intervalSec = Params::netCheckIntervalSec;
                if (intervalSec > 0
                    && now - lastLinkPrintAt >= std::chrono::seconds(intervalSec)) {
                    lastLinkPrintAt = now;
                    const std::string text = linkstats::FormatText(rep);
                    LOG(LOG_NETWORK, "\n", text.c_str());
                }
            }
        }

        // 无包时的自适应等待。SLikeNet 的 Receive() 只能非阻塞轮询（无"有包即唤醒"
        // 的事件句柄），固定 sleep 1ms 会让每个取包空隙平摊约 1ms、最坏约 2ms
// （完整说明见 _comment_backup 同名文件）
        if (!packet) {
            const auto now = std::chrono::steady_clock::now();
            if (now - lastPacketAt < std::chrono::milliseconds(kBurstWindowMs)) {
                const auto spinDeadline = now + std::chrono::microseconds(100);
                do {
                    // Windows：SwitchToThread 有同优先级就绪线程（含 RakNet 内部收包线程）
                    // 时立刻让出、无则即刻返回；非 Windows（Android/Termux 等）无此 API，
                    // 用 std::this_thread::yield()（sched_yield），语义同为"让出一次时间片"。
#ifdef _WIN32
                    ::SwitchToThread();
#else
                    std::this_thread::yield();
#endif
                    packet = peer->Receive();
                } while (!packet && !m_is_disconnect
                                 && std::chrono::steady_clock::now() < spinDeadline);
            }
            if (!packet) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                continue;
            }
            // 自旋期拿到包：直接落入下方 switch 处理（等效于循环步进里的 Receive）
        }

        if (packet) {
            // 长度为 0 的包必须在这里拦掉：下面 `packet->data[0]` 是越界读，
            if (packet->length == 0) {
                LOG(LOG_WARN, "Connect: dropping zero-length packet");
                continue;
            }
            lastPacketAt = std::chrono::steady_clock::now();
            switch (packet->data[0])
            {
            case ID_CONNECTION_REQUEST_ACCEPTED:
            {
                // addressSnapshot() 读到的一定是一致快照；本线程后续读也用局部量。
                const SLNet::SystemAddress addr = packet->systemAddress;
                setAddress(addr);
                // 链路报告的「会话时长」基准，记在本侧（steady_clock，不受系统时钟调整影响）。
                m_connectedAtMs.store(
                    std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now().time_since_epoch()).count(),
                    std::memory_order_relaxed);
                Logger::getInstance().log_("ID_CONNECTION_REQUEST_ACCEPTED", LOG_NETWORK);
                // 进服后超时放宽到 30 秒：旧值 5 秒过于激进，GC 停顿/重度 tick/
                // 网络抖动造成 5 秒无流量即误判 ID_CONNECTION_LOST 掉线。主动离服走
                // 显式 Disconnect，不依赖此超时，故放宽无副作用。
                peer->SetTimeoutTime(30000, addr);
                LOG(LOG_INFO, "Connect: ID_CONNECTION_REQUEST_ACCEPTED received, address: ", addr.ToString(true));
                // 只在本分支需要：原先在每次收包都构造一次（含虚表的非平凡对象）。
                RequestNetworkSettings r;
                r.ProtocolVersion = MinecraftBedrockProtocolVersion;
                WritePacket(r);
                //std::cout << "Our connection request has been accepted." << std::endl;
                break;
            }

            case ID_DISCONNECTION_NOTIFICATION:
                Logger::getInstance().log_("ID_DISCONNECTION_NOTIFICATION", LOG_NETWORK);
                //std::cout << "We have been disconnected." << std::endl;
                if (is_disconnect_exit.load(std::memory_order_acquire))
                    Params::RequestExit(0);   // S30：请求主线程退出，不在工作线程 exit()
                // 正常/异常的传输层关闭通知：触发统一的丢失处理（幂等），
                // 置标志后下一轮循环顶退出，不再空转。
                OnTransportLost("disconnection notification");
                break;

            case ID_CONNECTION_LOST:
                Logger::getInstance().log_("ID_CONNECTION_LOST", LOG_NETWORK);
                if (is_disconnect_exit.load(std::memory_order_acquire))
                    Params::RequestExit(0);   // S30（同上）
                // 连接丢失（超时/网络中断）：原来仅记日志，是静默死亡的主路径。
                OnTransportLost("connection lost");
                break;

            case ID_CONNECTION_ATTEMPT_FAILED:     // 连接尝试失败
                Logger::getInstance().log_("ID_CONNECTION_ATTEMPT_FAILED", LOG_NETWORK);
                if (is_disconnect_exit.load(std::memory_order_acquire))
                    Params::RequestExit(0);   // S30（同上）
                // 握手阶段连接失败：同样必须让等待方解除阻塞、两线程退出，
                // 否则 connect 调用方永远等不到结果。
                OnTransportLost("connection attempt failed");
                break;
            case RakNetID:
            {
                // 收到普通消息
                HandlePacket((unsigned char*)packet->data + 1, packet->length - 1);
                break;  // 原实现缺 break：落入 default 是空操作但属多余控制流
            }
            default:
                break;
            }
        }
    }

    // 注意：这里不 delete peer。发送线程可能正停在 peer->Send(...)，立即 delete 是互删竞态。
    // peer 统一由析构函数释放（析构只在两个工作线程都退出之后发生）。
}
// 零拷贝版本：结果写入 thread_local 缓冲并返回其指针（8 字节）。
// 返回 nullptr 表示 SHA256 失败，调用方必须判空（按校验失败处理）。
const uint8_t* ConnectInstance::computeGcmSignInto(const uint8_t* payload, size_t len,
                                                   const vector<uint8_t>& aeskey,
                                                   uint64_t num)
{
    // 同一个 thread_local 复用：输出缓冲是本函数专有。
    thread_local unsigned char t_hash[32];

    // 显式小端逐字节展开发送/接收序号：不依赖主机序，也不对非平凡类型做 memcpy。
    unsigned char ulong[8];
    for (int i = 0; i < 8; ++i) {
        ulong[i] = static_cast<unsigned char>((num >> (8 * i)) & 0xFFu);
    }

    if (!calculate_sha256_parts(ulong, 8, payload, len,
                                aeskey.data(), aeskey.size(), t_hash)) {
        return nullptr;
    }
    return t_hash;
}
void ConnectInstance::AESInitialize(std::vector<unsigned char> key256)
{
    // key256 已是按值传入的本地副本，再拷贝到 key 是一次多余的 32 字节堆分配+复制；
    // 直接移动接管即可。
    std::vector<unsigned char> key = std::move(key256);
    // CTR 的初始计数器块 = key 前 12 字节 + 固定尾 `00 00 00 02`。
    // 契约由 20 份外部实现交叉验证（无一例外）：
    if (key.size() < 32) {
        // 契约要求 32 字节密钥（AES-256）；不足则拒绝，避免静默用坏密钥。
        LOG(LOG_ERROR, "AESInitialize: key too short (", key.size(), " bytes, expected 32)");
        return;
    }
    std::vector<unsigned char> iv(key.begin(), key.begin() + 12);
    iv.push_back(0x00);
    iv.push_back(0x00);
    iv.push_back(0x00);
    iv.push_back(0x02);
    SendKey = std::make_unique<AesGcm>(key, iv, false);
    RecvKey = std::make_unique<AesGcm>(key, iv, true);
    // 最后一步用 release 发布：发送线程 acquire 读到 true 时，上面的 SendKey 与
    // 更早的 setSessionKey() 写入的 SESSING_KEY 都已经可见（否则是未同步读写）。
    is_servertoclient.store(true, std::memory_order_release);
}
int ConnectInstance::WritePacket(PacketBase& Packet) {
    // 已断开 / 传输层判死：连序列化都省掉，直接返回 -1 让上层停止投递。
    // 原来会继续 Serializ + appendDataWithTimeout（缓冲已 shutdown 时立即失败），
    // 并在每次调用打一条 "timeout waiting for send thread" 的误导性 WARN。
    if (m_transport_lost.load(std::memory_order_acquire)
        || m_is_disconnect.load(std::memory_order_acquire)) return -1;
    // 自动保活埋点（唯一收口）：命令类出站包（Commands 77 / CommandBlockUpdate 78 /
    switch (Packet.ID()) {
    case IDSettingsCommand:
    case IDCommandRequest:
    case IDCommandBlockUpdate:
        if (ClientInstance* ci = getClientInstance()) ci->NoteCommandSent();
        break;
    default:
        break;
    }
    vector<uint8_t> data = Packet.Serializ();
    // 命令类包超长直接拒投（唯一收口，覆盖 engine.command / NeoLib / prism 全部通道）。
    if (IsCommandClassPacket(Packet.ID()) && data.size() > kMaxCommandPacketBytes) {
        LOG(LOG_WARN, "[ConnectInstance] 命令包超长已拒投 id=", (int)Packet.ID(),
            " size=", (int)data.size(), " limit=", (int)kMaxCommandPacketBytes,
            "（服务端会以 bad_packet 断开连接，故不发）");
        return -2;
    }
    // 出站取证：--server-trace 时把实际发出的字节写进 server_packets.log（tx 行）。
    ServerPacketTrace::RecordTx(Packet.ID(), data.data(), data.size());
    noteUrgentPacket(Packet.ID());
    // 使用带超时的版本，避免 SendPacket 线程被节流时永久阻塞调用线程。
    const bool cmdClass = IsCommandClassPacket(Packet.ID());
    const int attempts = cmdClass ? 3 : 1;
    bool success = false;
    for (int i = 0; i < attempts; ++i) {
        success = m_buffer.appendDataWithTimeout(data.data(), data.size(),
                                                 std::chrono::milliseconds(500));
        if (success) break;
        // 已断开就别再试了：appendDataWithTimeout 会立刻返回 false，但重试也没意义。
        if (m_transport_lost.load(std::memory_order_acquire)
            || m_is_disconnect.load(std::memory_order_acquire)) break;
        if (i + 1 < attempts) {
            LOG(LOG_VERBOSE, "WritePacket: 命令类包背压，重试 ", i + 2, "/", attempts,
                " id=", (int)Packet.ID(), " size=", (int)data.size());
        }
    }
    if (!success) {
        LOG(LOG_WARN, "WritePacket: timeout waiting for send thread (id=", (int)Packet.ID(),
            " cmdClass=", (int)(cmdClass ? 1 : 0), " attempts=", attempts,
            " data size: ", data.size(), ")");
        return -1;
    }
    return 0;
}
int ConnectInstance::WritePacket(const std::string& Packet)
{
    if (Packet.empty()) return 0;   // 空包无事可做，不进入锁与副本
    if (m_transport_lost.load(std::memory_order_acquire)
        || m_is_disconnect.load(std::memory_order_acquire)) return -1;
    ServerPacketTrace::RecordTx(0, (const uint8_t*)Packet.data(), Packet.size());
    bool success = m_buffer.appendDataWithTimeout(
        (const uint8_t*)Packet.data(), Packet.size(), std::chrono::milliseconds(500));
    if (!success) {
        LOG(LOG_WARN, "WritePacket(string): timeout waiting for send thread");
        return -1;
    }
    return 0;
}
int ConnectInstance::WritePacket(const std::vector<uint8_t>& Packet)
{
    if (m_transport_lost.load(std::memory_order_acquire)
        || m_is_disconnect.load(std::memory_order_acquire)) return -1;
    ServerPacketTrace::RecordTx(0, Packet.data(), Packet.size());
    bool success = m_buffer.appendDataWithTimeout(Packet.data(), Packet.size(), std::chrono::milliseconds(500));
    if (!success) {
        LOG(LOG_WARN, "WritePacket(vector): timeout waiting for send thread (size: ", Packet.size(), ")");
        return -1;
    }
    return 0;
}
int ConnectInstance::WriteFramedBatch(const uint8_t* framed, size_t size, uint32_t commands)
{
    // 与 WritePacket 同一前置判据：断开/判死后一个字节也不入队，让上层按「未投递」重试或放弃。
    if (m_transport_lost.load(std::memory_order_acquire)
        || m_is_disconnect.load(std::memory_order_acquire)) return -1;
    // 自动保活埋点必须与逐条路径等价（见 WritePacket 的说明）：命令爆发判定依赖条数。
    if (commands > 0) {
        if (ClientInstance* ci = getClientInstance()) ci->NoteCommandSentBulk(commands);
    }
    ServerPacketTrace::RecordTxFramed(framed, size);
    // 整批一次入队：一次加锁、一次容量判断、一次 memcpy（帧头已由调用方写好）。
    if (!m_buffer.appendFramed(framed, size, std::chrono::milliseconds(500))) {
        LOG(LOG_WARN, "WriteFramedBatch: timeout waiting for send thread (size: ", size,
            ", commands: ", commands, ")");
        return -1;
    }
    return 0;
}

void ConnectInstance::Connect() {
    if (m_is_disconnect) {
        m_is_disconnect = false;
        peer = new SLNet::RakPeer();

        //peer->ApplyNetworkSimulator(0.2f, 0, 0);
        // Windows 下等价；POSIX 侧为 no-op（nanosleep 本就高分辨率）。
        // m_timer_period_raised 仍记录「本对象提升过一次」，析构时据此配对释放。
        platform::RaiseTimerResolution();
        m_timer_period_raised = true;

        // 两个工作线程各持一份 self 引用，最后一个引用消失才析构本对象 —— 见头文件的
        // 「线程生命周期契约」。这样即使调用方立刻 reset() 掉连接，工作线程也不会访问到
        // 已析构的 m_buffer / m_callback / peer。
        std::shared_ptr<ConnectInstance> self = shared_from_this();
        m_recv_thread = std::thread([self]() { self->ThreadHandle(); });
        m_send_thread = std::thread([self]() { self->SendPacket(); });
        m_recv_thread.detach();
        m_send_thread.detach();
    }
    return;
}
void ConnectInstance::HandlePacket(unsigned char* data, size_t length) {
    // 断开后不再派发：Disconnect() 已置位 m_is_disconnect，避免工作线程经回调链
    // 访问已开始析构的 ClientInstance。
    if (m_is_disconnect) return;
    if (data == nullptr || length == 0) {
        LOG(LOG_ERROR, "HandlePacket: Invalid input (null data or zero length)");
        return;
    }

    try {
        // 收包热路径。用 thread_local 复用缓冲代替每包新建 vector：HandlePacket 只由单个
        // 接收线程调用，thread_local 免锁且线程安全；后续 decrypt / Decompress / resize
        // 都在同一块缓冲上原地进行。
        thread_local std::vector<uint8_t> t_packetdata;
        t_packetdata.assign(data, data + length);
        std::vector<uint8_t>& packetdata = t_packetdata;

        if (is_servertoclient.load(std::memory_order_acquire)) {
            if (!RecvKey) {
                LOG(LOG_ERROR, "HandlePacket: RecvKey not initialized");
                return;
            }
            if (!RecvKey->decrypt(packetdata)) {
                LOG(LOG_ERROR, "HandlePacket: Failed to decrypt packet");
                return;
            }
            if (packetdata.size() < 8) {
                LOG(LOG_ERROR, "HandlePacket: Packet too short for signature (size: ", packetdata.size(), ")");
                return;
            }
            unsigned char gcmsign[8];
            memcpy(gcmsign, packetdata.data() + packetdata.size() - 8, 8);
            packetdata.resize(packetdata.size() - 8);

            if (SESSING_KEY.empty()) {
                LOG(LOG_ERROR, "HandlePacket: SESSING_KEY is empty");
                return;
            }
            // 零拷贝校验签名：直接对 packetdata 做分段哈希（不再整段复制进临时缓冲），
            // 结果放在函数内 thread_local，调用方只读 8 字节。返回 nullptr 表示 SHA256
            // 失败（按校验失败处理）。
            const uint8_t* sign = computeGcmSignInto(packetdata.data(), packetdata.size(), SESSING_KEY,
                                                     m_recvnum.load(std::memory_order_relaxed));
            if (!sign || memcmp(gcmsign, sign, 8) != 0) {
                LOG(LOG_ERROR, "HandlePacket: HMAC signature mismatch");
                return;
            }
            m_recvnum.fetch_add(1, std::memory_order_relaxed);
        }

        if (is_networksetting.load(std::memory_order_acquire)) {
            if (!m_algorithm) {
                LOG(LOG_ERROR, "HandlePacket: Compression algorithm not initialized");
                return;
            }
            // 零分配解压：写进 thread_local 复用缓冲，避免每包一次大分配。
            // 必须用**另一个**缓冲（不能 in-place）：DecompressInto 会先 clear() 目标再读输入。
            thread_local std::vector<uint8_t> t_decompressed;
            const size_t compressed_size = packetdata.size();
            if (!m_algorithm->DecompressInto(packetdata, t_decompressed)) {
                LOG(LOG_ERROR, "HandlePacket: Failed to decompress packet (compressed size: ", compressed_size, ")");
                return;
            }
            // 后续解析走解压后的缓冲。用 swap 而非赋值/移动：
            // 换出后 t_packetdata 拿到解压缓冲的旧容量，下一包 assign 时可直接复用，
            // 两个缓冲的角色在包间自然交替，不会造成容量抖动。
            packetdata.swap(t_decompressed);
            // ⚠ 交替之后必须补这一次预留：交换把「解压后的大容量」交给了
            // t_packetdata，t_decompressed 只剩「压缩后」的小容量；下一包它是解压
            // 目标，resize 到解压后大小会超出容量 ⇒ 每包一次 free + alloc。
            // 按本包解压后的大小补齐后，两边的容量都稳定在解压后量级，稳态零分配。
            if (t_decompressed.capacity() < packetdata.size()) {
                t_decompressed.reserve(packetdata.size());
            }
        }

        if (packetdata.empty()) {
            LOG(LOG_WARN, "HandlePacket: Packet data is empty after processing");
            return;
        }

        BinaryReader br(packetdata.data(), packetdata.size(), BinaryReader::borrow);
        while (br.m_pointer < packetdata.size()) {
            uint32_t packetlength = br.ReadVarUInt();
            if (packetlength == 0) {
                LOG(LOG_ERROR, "HandlePacket: Invalid packet length (zero)");
                break;
            }
            if (packetlength > 16 * 1024 * 1024) {
                LOG(LOG_ERROR, "HandlePacket: Packet length exceeds maximum allowed size (", packetlength, ")");
                break;
            }
            if (br.m_pointer + packetlength > packetdata.size()) {
                LOG(LOG_ERROR, "HandlePacket: Packet length exceeds buffer (length: ", packetlength, ", remaining: ", packetdata.size() - br.m_pointer, ")");
                break;
            }

            const uint8_t* packet_raw = static_cast<const uint8_t*>(br.Read(packetlength));
            if (!packet_raw) {
                LOG(LOG_ERROR, "HandlePacket: Failed to read packet data");
                break;
            }

            // 借用构造：packet_raw 指向 packetdata 内部，生命周期受 packetdata 保护
            // 原实现：const_cast + BinaryReader(void*, int) 拷贝 packetlength 字节 → 每包 1 次 alloc+memcpy
            BinaryReader br2(packet_raw, packetlength, BinaryReader::borrow);
            uint32_t packetid = 0;
            uint32_t id_len = br2.ReadVarUInt32(packetid);
            // 注意：这些分支必须 break 而不是 continue。外层循环按「varint 长度 + 包体」
            // 前进，而 br/br2 位于同一个包体内；continue 会让外层从包体开头继续读长度，
            // 把坏包的内容当成后续包头解析，可能派发出伪造的包 ID。
            if (id_len == 0) {
                LOG(LOG_ERROR, "HandlePacket: Failed to read packet ID");
                break;
            }
            if (id_len > packetlength) {
                LOG(LOG_ERROR, "HandlePacket: Packet ID length exceeds packet size");
                break;
            }

            size_t payload_size = packetlength - id_len;
            const uint8_t* payload_data = static_cast<const uint8_t*>(br2.Read(payload_size));
            if (!payload_data && payload_size > 0) {
                LOG(LOG_ERROR, "HandlePacket: Failed to read packet payload");
                break;
            }

            // 入站包全量记录（server_packets.log）：必须在任何分发之前 ——
            // 否则「没有 Python 监听者」或处理器抛异常的包会漏记，而断线取证
            // 恰恰需要断线前最后几个包。关闭时只剩一次布尔判断。
            ServerPacketTrace::Record(packetid, payload_data, payload_size);

            // 全包监听：ListenAllPackets() 生效期间把原始包体推成 engine 事件
            // ⚠ 必须先判「有没有监听者」再拷包体：
            if (NeoOmegaListenAllPacketsActive() && !engine_no_handlers_fast("on_any_packet")) {
                std::vector<uint8_t> pkt_payload;
                if (payload_size > 0 && payload_data)
                    pkt_payload.assign(payload_data, payload_data + payload_size);
                // 投池派发：载荷随任务移动，接收线程不取 GIL、不建 PyObject
                const int pid = (int)packetid;
                std::function<void()> pkt_task = [pid, pkt = std::move(pkt_payload)]() {
                    PythonEventEngine e;
                    e.trigger("on_any_packet", pid, pkt);
                };
                if (!engine_submit_event_task(pkt_task)) pkt_task();
            }

            // 先查注册表再决定是否构造 payload：绝大多数包没有 Python 监听者。
            // trySnapshotHandlers 用一次加锁完成「查处理器 + 取快照」；快照缓冲用 thread_local 复用。
            thread_local std::vector<std::shared_ptr<PyEventHandler>> t_snapshot;
            const bool has_py_handlers = m_event_wrapper->trySnapshotHandlers(packetid, t_snapshot);
            const bool log_dis = (packetid == IDDisconnect) && Params::dislog;

            // 有 Python 监听者时直接构造共享载荷（一次分配 + 一次拷贝）：
            std::shared_ptr<const std::string> shared_payload;
            if (has_py_handlers) {
                shared_payload = payload_size > 0
                    ? std::make_shared<const std::string>(
                          reinterpret_cast<const char*>(payload_data), payload_size)
                    : std::make_shared<const std::string>();
            }

            // dis.log 路径（默认关闭，--dislog 开启）才需要 t_payload 这份拷贝。
            thread_local std::string t_payload;
            if (log_dis) {
                // 先 clear：payload_size==0 时不会进入 assign，
                // 不清会把上一个包的残留内容写进日志。
                t_payload.clear();
                if (payload_size > 0) {
                    t_payload.assign(reinterpret_cast<const char*>(payload_data), payload_size);
                }
            }

            // ID=5 的内核事件触发时写入 dis.log（默认关闭，--dislog 开启：
            // 同步写文件 + flush 在接收热路径上代价高，仅排查问题时打开）
            // 复用 static ofstream 避免每包重新打开/关闭文件
            if (log_dis) {
                static std::mutex dis_log_mutex;
                static std::ofstream dis_log;
                std::lock_guard<std::mutex> lock(dis_log_mutex);
                if (!dis_log.is_open()) {
                    dis_log.open("dis.log", std::ios::app);
                }
                if (dis_log.is_open()) {
                    auto now = std::chrono::system_clock::now();
                    auto now_time = std::chrono::system_clock::to_time_t(now);
                    std::tm time_info;
#ifdef _WIN32
                    localtime_s(&time_info, &now_time);
#else
                    localtime_r(&now_time, &time_info);
#endif
                    dis_log << std::put_time(&time_info, "[%Y-%m-%d %H:%M:%S]")
                            << " [KernelEvent ID=5] payload_size=" << t_payload.size()
                            << " payload=" << t_payload << '\n';
                    // std::endl 本身就等价于 '\n' + flush()，后面再调 flush() 是重复的。
                    // 这里显式 flush 一次即可（仅 --dislog 开启时执行，不影响正常路径）。
                    dis_log.flush();
                }
            }

            // ★ 派发次序：C++ 回调先跑，Python 任务后入队 ★
            // ⚠ 唯一例外是 Disconnect(5)：它的 C++ 回调会 Clear 掉 BlockDataStore /
            const bool enqueue_python_after_cpp = (packetid != IDDisconnect);
            if (has_py_handlers && !enqueue_python_after_cpp) {
                // 快照已在上面同一次加锁中取好，这里直接锁外派发（共享载荷零拷贝）
                m_event_wrapper->invokeHandlersSnapshot(t_snapshot, std::move(shared_payload),
                                                        (uint32_t)packetid);
            }
            // 服务端包违规告警（156）：**在通用分派之前**解析并写日志。
            if (packetid == IDPacketViolationWarning) {
                PacketViolation pv;
                if (PacketViolation::Parse(payload_data, payload_size, pv)) {
                    LOG(LOG_WARN, "[PacketViolation] type=", pv.TypeName(), "(", pv.type,
                        ") severity=", pv.SeverityName(), "(", pv.severity,
                        ") packet=", pv.packetId, " context=\"", pv.context, "\"");
                    // 命令类包超长是我们自己拦得住的问题，单独给一条可操作的提示。
                    if (IsCommandClassPacket((uint32_t)pv.packetId)) {
                        LOG(LOG_WARN, "[PacketViolation] 命令包 ", pv.packetId,
                            " 超出服务端上限（", (int)kMaxCommandPacketBytes,
                            " 字节）—— 请把命令拆短，超长会被本地拒投，不会再发出去");
                    }
                    // 推给 Python：插件可以据此降级（例如把消息再切细、暂停批量发送）。
                    // 事件名 on_packet_violation，参数 (type, severity, packetId, context)。
                    // 无监听者时 engine_no_handlers_fast 直接返回，不取 GIL。
                    {
                        PythonEventEngine pv_engine;
                        pv_engine.trigger("on_packet_violation", pv.type, pv.severity,
                                          pv.packetId, pv.context);
                    }
                } else {
                    LOG(LOG_WARN, "[PacketViolation] 156 负载解析失败 size=", (int)payload_size);
                }
            }

            m_callback->invokeCallback(packetid, payload_data, payload_size);

            // 非 Disconnect 包：C++ 副作用已生效，现在才把 Python 任务入队（见上文说明）。
            if (has_py_handlers && enqueue_python_after_cpp) {
                m_event_wrapper->invokeHandlersSnapshot(t_snapshot, std::move(shared_payload),
                                                        (uint32_t)packetid);
            }

            if (packetid == IDDisconnect) {
                LOG(LOG_WARN, "HandlePacket: Disconnect packet received (ID ", packetid, ")");
            }
        }
    }
    catch (const std::exception& e) {
        LOG(LOG_ERROR, "HandlePacket exception: ", e.what());
    }
    catch (...) {
        LOG(LOG_ERROR, "HandlePacket unknown exception");
    }
}

void ConnectInstance::ClearUserEvent() {
    m_event_wrapper->clearUserEvent();
}
void ConnectInstance::ClearKernelEvent() {
    m_event_wrapper->clearKernelEvent();
}
void ConnectInstance::ClearAllEvent() {
    m_event_wrapper->clearAllEvent();
}
void ConnectInstance::markDisconnected() {
    ClientInstance* inst = m_instance.load(std::memory_order_acquire);
    if (inst) inst->markDisconnected();
}

void ConnectInstance::RegisterReceiveCallBack(uint32_t id, ReceiveCallback callback)
{
    m_callback->registerReceiveCallback(id, callback);
}
void ConnectInstance::RegisterReceiveCallBack(uint32_t id, PyObject* callback, bool is_kernel,
                                              int priority)
{
    m_event_wrapper->registerEventHandler(id, PyEventHandler(callback, is_kernel), priority);
}

// 新版新增的对外接口：把回调登记为「结构化」载荷 —— 回调收到的不再是原始字节，
// PyEventHandler 的第三个实参 structured 默认 false，这里必须显式传 true，
void ConnectInstance::RegisterStructuredReceiveCallBack(uint32_t id, PyObject* callback,
                                                        bool is_kernel, int priority)
{
    m_event_wrapper->registerEventHandler(id, PyEventHandler(callback, is_kernel, true), priority);
}

void ConnectInstance::UnregisterReceiveCallBack(uint32_t id, PyObject* callback)
{
    m_event_wrapper->unregisterEventHandler(id, callback);
}
