#include "ClientInstance.h"
#include "TimeUtils.h"            // 与其它模块共用的 NowMs
#include "Disconnect.h"       // 出站 packet_disconnect(5)：quitGame 的离服包
#include "SubChunkClient.h"       // ClearBlockCache：断线时清空子区块方块缓存
#include "BlockDataStore.h"       // 断线时清空方块实体 NBT 缓存
#include "EntityStateStore.h"     // 断线时清空实体状态缓存
#include "ActorDataStore.h"       // 断线时清空实体元数据缓存
#include "StructureRequestManager.h"   // 断线时清空挂起的结构请求
#include "NeoLib.h"                       // 断线时清空玩家/实体登记表（会话级视图）
#include "platform/PlatformThread.h"   // 跨平台线程优先级提升
#include <chrono>
#include <thread>
#ifdef _WIN32
#include <windows.h>
#endif

// 定义在 Python/engine_container.cpp：每 tick 主动把机器人手持推给服务端。
extern void EngineHeldTick();

void ClientInstance::disconnectLocked()
{
    // ⓪-1 自动保活复位：本局结束，命令窗口与「自动拥有心跳」这一事实都不再有意义。
    //      若心跳是自动保活打开的，这里顺手关掉，避免下一局在插件没要求的情况下继续
    //      凭空发 PlayerAuthInput（外部显式开的心跳不受影响：所有权早已交还）。
    ResetAutoKeepAlive();

    // ⓪ 清空本地玩家状态。纯状态清理，不参与下面四步的顺序约束：断开后插件再查玩家
    //    状态（PythonAPI 的 GetSnapshot / runLoopAuthInput）会立刻得到“无本地玩家”，
    //    而不是上一局的残余位置与 EntityRuntimeID。
    m_localPlayer->Reset();

    // ⓪′ 清空子区块方块缓存。缓存键是**世界坐标**，跨局没有任何意义：重连后同一
    //     坐标可能已是另一个世界的方块。不清会让 GetBlockRuntimeIDByBlockPos 在
    //     新局里返回上一局的方块（脏读），且永远不会自愈（命中即返回）。
    SubChunkClient::ClearBlockCache();

    // ⓪″ 清空其余「会话内才有意义」的服务端状态。键都是世界坐标或本局 runtime id，
    BlockDataStore::Clear();
    EntityStateStore::Clear();
    ActorDataStore::Clear();
    StructureRequestManager::ClearPending();
    // 玩家/实体登记表（Core/NeoLib.cpp）。同上：它们的删除只来自 63-Remove /
    // 1-RemoveActor 这两个包，断线时服务端不会补发 ⇒ 不清就跨局累积旧服玩家
    // 与没等到 RemoveActor 的实体（重连越多攒得越多）。
    NeoClearPlayerAndEntityState();

    // ① 通知 BaseTick 退出（它在循环顶与睡醒后各检查一次）
    m_is_disconnect.store(true, std::memory_order_release);

    // ② 让发送缓冲停机：ConnectInstance::Disconnect() 内部的 m_buffer.shutdown()
    //    会唤醒卡在背压 wait_for（最长 500ms）里的 WritePacket，使 tick 线程
    //    能在「至多一个 tick 体」内走完并退出；否则 ③ 要等满背压超时。
    if (m_connection) {
        m_connection->Disconnect();
    }

    // ③ join tick 线程 —— 必须在释放连接对象之前（原因见头文件注释）。
    //    BaseTick 全程不触碰 Python，因此持 GIL 的调用方 join 它不会 ABBA 死锁。
    if (m_baseTick.joinable()) {
        m_baseTick.join();
    }

    // ④ 断开回指并释放引用。此刻 tick 线程已退出，工作线程也只经由
    //    getClientInstance() 读回指（现已置空），无任何线程再解引用连接对象。
    {
        std::lock_guard<std::mutex> lk(m_connection_mutex);
        if (m_connection) {
            m_connection->clearClientInstance();
            m_connection.reset();
        }
    }
    // m_localPlayer / m_session_info 由智能指针自动释放
}

// 退出游戏：完整离服流程（三段式）
// * prism 的 ② 是固定 `sleep(300ms)`。本工程**不能**在持 GIL 的 Python 线程里盲睡：
bool ClientInstance::quitGame(const std::string& message, int flushTimeoutMs)
{
    // 先取连接快照（持 m_connection_mutex），后续所有判断与写包都用这一份。
    // 用 shared_ptr 而非裸指针：下面的 flush 等待会释放 GIL（若调用方持 GIL 更如此），
    // 期间另一线程可能跑完 disconnect() 把 m_connection reset 掉。
    std::shared_ptr<ConnectInstance> conn = getInstanceShared();
    if (!conn) {
        // 未连接：仍然把本地与生命周期收干净，但一个包都不发。
        // 幂等 —— 重复调用 quitGame() 等价于重复调用 disconnect()。
        LOG(LOG_WARN, "[ClientInstance] quitGame(): not connected, teardown only");
        // 事件在拆线前补发一次（ok=false）：插件可能需要知道「有人请求了离服
        const std::function<void(const std::string&, bool)> handel = takeQuitGameHandle();
        if (handel) handel(message, false);
        disconnect();
        return false;
    }

    // ---- ⓪ 触发 on_quit_game（在拆线**之前**） ----
    {
        // 同上：takeQuitGameHandle() 取锁内副本，避免与 SetQuitGameHandle 跨线程竞争。
        const std::function<void(const std::string&, bool)> handel = takeQuitGameHandle();
        if (handel) handel(message, true);
    }

    // ---- ① 发离服包 packet_disconnect(5) ----
    // hide_disconnect_reason 的口径取 FFM：message 为空 => hide=true =>
    // 客户端侧不弹断开屏、直接回服务器列表。
    Disconnect d{};
    d.reason = 0;                    // unknown —— 客户端主动离开时服务端不看这个字段
    d.message = message;
    d.hideDisconnectReason = message.empty();
    const std::vector<unsigned char> frame = d.Serializ();

    // 同步写包：走 conn 的线程安全入口。这里不包 Py_BEGIN_ALLOW_THREADS ——
    // 本函数是 C++ 成员，不知调用方有没有 GIL；WritePacket 内部的背压等待是
    // 有界的（wait_for + 超时），不会无限阻塞。
    const int written = conn->WritePacket(frame);
    LOG(LOG_INFO, "[ClientInstance] quitGame(): disconnect(5) sent, hide=",
        (int)d.hideDisconnectReason, ", msg_len=", message.size(), ", rc=", written);

    // ---- ② 等 flush ----
    if (flushTimeoutMs > 0 && written >= 0) {
        // 先让出一次 CPU：发送线程通常正阻塞在 waitForData 上，
        // 需要一次调度才能取走刚写入的数据（CV 通知到来前的常规竞态窗口）。
        std::this_thread::yield();
        if (!conn->waitSendBufferEmpty(std::chrono::milliseconds(flushTimeoutMs))) {
            LOG(LOG_WARN, "[ClientInstance] quitGame(): flush timeout after ",
                flushTimeoutMs, "ms, tearing down with data still queued");
        }
    }

    // ---- ③ 拆连接 ----
    // 复用既有四步顺序约束（置 m_is_disconnect -> ConnectInstance::Disconnect ->
    // join tick -> 释放引用），不另写一套。
    disconnect();
    return true;
}

// 自动保活：命令爆发后自动打开 PlayerAuthInput 心跳
// 同步），这期间心跳不能断；120s 足以覆盖积压消化，又不会长期占用心跳通道。
namespace {
constexpr long long kAutoKeepAliveWindowMs = 5000;       // 命令计数窗口
constexpr uint32_t  kAutoKeepAliveCommandThreshold = 8;  // 窗口内命中阈值（条）
constexpr long long kAutoKeepAliveHoldMs = 120000;       // 最后一条命令后的保持时长

using timeutil::NowMs;
} // namespace

void ClientInstance::NoteCommandSent()
{
    // 插件显式关过心跳：绝不自动重开（否则导入的命令爆发会把它反复拉起，
    // 每帧带下坠位置，玩家就越掉越远）。一次 relaxed load 即返回。
    if (m_autoKeepAliveBlocked.load(std::memory_order_relaxed)) return;
    // 每包一次的热路径：窗口计数全部走原子量，且心跳已开时只多一次 load 就返回，
    // 不进锁（命令爆发时可达 ~1000 次/秒，不能在这里做任何重活）。
    const long long now = NowMs();
    const long long win = m_cmdWindowStartMs.load(std::memory_order_relaxed);
    if (win == 0 || now - win >= kAutoKeepAliveWindowMs) {
        m_cmdWindowStartMs.store(now, std::memory_order_relaxed);
        m_cmdCountInWindow.store(1, std::memory_order_relaxed);
    } else {
        m_cmdCountInWindow.fetch_add(1, std::memory_order_relaxed);
    }
    m_lastCommandMs.store(now, std::memory_order_relaxed);

    if (m_cmdCountInWindow.load(std::memory_order_relaxed) < kAutoKeepAliveCommandThreshold) return;
    if (m_source_auth_input.load(std::memory_order_acquire)) return;   // 心跳已开，无事可做
    // 未进过游戏（还在进服/主菜单）：不提前打开。此时没有位置，runLoopAuthInput 也
    // 不会真的发包，还会改变「进游戏前的默认状态」，收益为零、风险非零。
    if (!WasInGameThisSession()) return;

    std::lock_guard<std::mutex> lk(m_keepAliveMutex);
    if (m_source_auth_input.load(std::memory_order_relaxed)) return;   // 双重检查（并发外部开启）
    m_autoKeepAliveOwned.store(true, std::memory_order_release);
    m_source_auth_input.store(true, std::memory_order_release);
    LOG(LOG_INFO, "[ClientInstance] auto keep-alive: auth input enabled (>= ",
        (int)kAutoKeepAliveCommandThreshold, " commands within ",
        (long long)kAutoKeepAliveWindowMs, "ms)");
}

void ClientInstance::NoteCommandSentBulk(uint32_t count)
{
    if (count == 0) return;
    if (m_autoKeepAliveBlocked.load(std::memory_order_relaxed)) return;
    // 与 NoteCommandSent 同一套原子量语义，只是把 count 次累加压成一次 RMW。
    // settingscommand_batch 一次可提交上万条 140 帧，逐条调用会在发送热路径上
    // 白跑上万次 fetch_add + 上万次 NowMs()（后者是 steady_clock 读，非免费）。
    const long long now = NowMs();
    const long long win = m_cmdWindowStartMs.load(std::memory_order_relaxed);
    if (win == 0 || now - win >= kAutoKeepAliveWindowMs) {
        m_cmdWindowStartMs.store(now, std::memory_order_relaxed);
        m_cmdCountInWindow.store(count, std::memory_order_relaxed);
    } else {
        m_cmdCountInWindow.fetch_add(count, std::memory_order_relaxed);
    }
    m_lastCommandMs.store(now, std::memory_order_relaxed);

    if (m_cmdCountInWindow.load(std::memory_order_relaxed) < kAutoKeepAliveCommandThreshold) return;
    if (m_source_auth_input.load(std::memory_order_acquire)) return;
    if (!WasInGameThisSession()) return;

    std::lock_guard<std::mutex> lk(m_keepAliveMutex);
    if (m_source_auth_input.load(std::memory_order_relaxed)) return;
    m_autoKeepAliveOwned.store(true, std::memory_order_release);
    m_source_auth_input.store(true, std::memory_order_release);
    LOG(LOG_INFO, "[ClientInstance] auto keep-alive: auth input enabled (>= ",
        (int)kAutoKeepAliveCommandThreshold, " commands within ",
        (long long)kAutoKeepAliveWindowMs, "ms)");
}

void ClientInstance::TickAutoKeepAlive()
{
    // BaseTick 每 50ms 调用一次。非自动持有（插件自己开的心跳 / 从未打开）→ 一次
    // acquire load 即返回，不进锁。
    if (!m_autoKeepAliveOwned.load(std::memory_order_acquire)) return;
    const long long last = m_lastCommandMs.load(std::memory_order_relaxed);
    if (last != 0 && NowMs() - last < kAutoKeepAliveHoldMs) return;

    std::lock_guard<std::mutex> lk(m_keepAliveMutex);
    if (!m_autoKeepAliveOwned.load(std::memory_order_relaxed)) return;  // 期间被外部接管
    m_autoKeepAliveOwned.store(false, std::memory_order_release);
    m_source_auth_input.store(false, std::memory_order_release);
    LOG(LOG_INFO, "[ClientInstance] auto keep-alive: auth input released after ",
        (long long)kAutoKeepAliveHoldMs, "ms without commands");
}

void ClientInstance::ResetAutoKeepAlive()
{
    std::lock_guard<std::mutex> lk(m_keepAliveMutex);
    // 只回收「自己开的那一次」：外部显式打开的心跳不在本组接口的所有权范围内。
    if (m_autoKeepAliveOwned.exchange(false, std::memory_order_acq_rel)) {
        m_source_auth_input.store(false, std::memory_order_release);
    }
    m_cmdWindowStartMs.store(0, std::memory_order_relaxed);
    m_cmdCountInWindow.store(0, std::memory_order_relaxed);
    m_lastCommandMs.store(0, std::memory_order_relaxed);
    // 新一局：解除「插件禁用心跳」，让自动保活回到默认行为。
    m_autoKeepAliveBlocked.store(false, std::memory_order_release);
}

void ClientInstance::BaseTick()
{
    // 现统一走 platform::RaiseCurrentThreadPriority()（Linux/Android 侧 best-effort，
    platform::RaiseCurrentThreadPriority();
    // steady_clock + sleep_until 精确控制 50ms 间隔：nextTick 累加式推进，sleep_until 会
    constexpr auto kTickPeriod = std::chrono::milliseconds(TickTiming::kTickMs);   // 20 TPS，唯一来源见 LocalPlayer.h
    constexpr int  kMaxCatchUpTicks = 5;                       // 最多追赶 5 个周期
    constexpr auto kBehindWarnInterval = std::chrono::seconds(5);   // 告警限频
    constexpr auto kSlowTickThreshold = std::chrono::milliseconds(100);

    auto nextTick = std::chrono::steady_clock::now();
    auto lastTickTime = nextTick;
    auto lastWarnTime = nextTick;
    while (!m_is_disconnect.load(std::memory_order_relaxed)) {
        nextTick += kTickPeriod;

        const auto beforeSleep = std::chrono::steady_clock::now();
        if (beforeSleep < nextTick) {
            std::this_thread::sleep_until(nextTick);
        }
        else {
            // 本轮 tick 体已吃掉超过一个周期，nextTick 落在过去。
            const auto behind = beforeSleep - nextTick;
            if (behind > kTickPeriod * kMaxCatchUpTicks) {
                // 长阻塞后的积压：重新对齐，不连刷（否则 Tick 会与墙钟脱钩）
                if (beforeSleep - lastWarnTime >= kBehindWarnInterval) {
                    LOG(LOG_WARN, "BaseTick: behind ",
                        (long long)std::chrono::duration_cast<std::chrono::milliseconds>(behind).count(),
                        "ms, resyncing tick base (period=", (long long)kTickPeriod.count(), "ms)");
                    lastWarnTime = beforeSleep;
                }
                nextTick = beforeSleep;
            }
            else {
                // 小幅落后：尽快追上，但主动让出 CPU，避免退化成功耗忙等
                std::this_thread::yield();
            }
        }
        if (m_is_disconnect.load(std::memory_order_relaxed)) break;

        // 实际间隔超过 100ms（2 倍预期）时告警（限频）：心跳过低会被服务端判定卡顿，
        // 停止处理命令。
        auto now = std::chrono::steady_clock::now();
        if (now - lastWarnTime >= kBehindWarnInterval) {
            auto actualInterval = std::chrono::duration_cast<std::chrono::milliseconds>(now - lastTickTime);
            if (actualInterval > kSlowTickThreshold) {
                LOG(LOG_WARN, "BaseTick: interval=", (long long)actualInterval.count(),
                    "ms (expected 50ms) - thread throttled");
                lastWarnTime = now;
            }
        }
        lastTickTime = now;

        // MSPT 只保留服务端计算。心跳是否达标由上面 kSlowTickThreshold 的告警覆盖，
        // 自动保活到期回收（见 NoteCommandSent）。必须放在心跳判断**之前**：
        try {
            TickAutoKeepAlive();
            EngineHeldTick();   // 主动手持同步：与心跳开关无关，每 tick 都要跑
            if (TickHandel != nullptr && m_source_auth_input) {
                TickHandel(this);
            }
        }
        catch (const std::exception& e) {
            LOG(LOG_ERROR, "[ClientInstance] tick handler threw: ", e.what());
        }
        catch (...) {
            LOG(LOG_ERROR, "[ClientInstance] tick handler threw unknown exception");
        }
        Tick.fetch_add(1, std::memory_order_relaxed);
        m_tickCv.notify_all();   // 唤醒 waitTicks
    }
}
unsigned long long ClientInstance::waitTicks(unsigned long long n, int timeout_ms) {
    const unsigned long long start = Tick.load(std::memory_order_relaxed);
    if (n == 0) return 0;
    const auto deadline = std::chrono::steady_clock::now()
        + std::chrono::milliseconds(timeout_ms > 0 ? timeout_ms : 4000);
    std::unique_lock<std::mutex> lk(m_tickCvMutex);
    for (;;) {
        const unsigned long long cur = Tick.load(std::memory_order_relaxed);
        if (cur - start >= n) return cur - start;
        if (m_is_disconnect.load(std::memory_order_acquire)) return cur - start;
        if (m_tickCv.wait_until(lk, deadline) == std::cv_status::timeout) {
            return Tick.load(std::memory_order_relaxed) - start;
        }
    }
}

void ClientInstance::StartTick()
{
    // S22：与 disconnectLocked 的 join() 同锁。std::thread 对象不允许并发
    // joinable()/赋值与 join()（双 join 是未定义行为）。
    std::lock_guard<std::mutex> lk(m_lifecycle_mutex);
    if (m_baseTick.joinable()) {
        LOG(LOG_WARN, "[ClientInstance] StartTick called but tick already running");
        return;
    }
    // 已断开则拒绝启动：disconnectLocked() 只在断开那一刻 join 一次，此后再起的 tick
    // 线程无人 join，会以 20 TPS 永久空转（且 getInstance() 已是 nullptr）。
    if (m_is_disconnect.load(std::memory_order_acquire)) {
        LOG(LOG_WARN, "[ClientInstance] StartTick ignored: instance already disconnected");
        return;
    }
    m_is_disconnect = false;   // 确保新线程能正常跑
    m_baseTick = std::thread(&ClientInstance::BaseTick, this);
}
void ClientInstance::SetTickHandle(std::function<void(ClientInstance*)> handel)
{
    TickHandel = handel;
}

// 全局实例三件套：安装 / 取用（带租约）/ 摘除退役
// 加租约」必须在同一临界区内完成；而这把锁只在安装/摘除/取用时短暂持有（无 I/O、
namespace {
std::mutex g_client_mutex;
}

void g_client_install(ClientInstance* inst)
{
    std::lock_guard<std::mutex> lk(g_client_mutex);
    g_client_instance = inst;
}

ClientInstance::Lease g_client_acquire()
{
    std::lock_guard<std::mutex> lk(g_client_mutex);
    if (g_client_instance == nullptr) return ClientInstance::Lease();
    return g_client_instance->acquireLease();
}

void g_client_uninstall()
{
    ClientInstance* old = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_client_mutex);
        old = g_client_instance;
        g_client_instance = nullptr;   // 此刻起不再发放新租约
    }
    if (old == nullptr) return;
    // ⚠ 两件事都不持 g_client_mutex：disconnect() 要 join tick 线程（毫秒级），
    //   退役可能立刻析构对象并再次进 disconnect()。指针已摘空，「新租约」这条路
    //   从此走不通，与在飞租约的竞争只发生在 m_leaseState 的原子量上。
    old->disconnect();
    old->retireSelf();   // 无在飞租约 ⇒ 立即析构；否则由最后一个归还者析构
}
