#pragma once
#include <cstdint>
#include <functional>
#include <thread>
#include <mutex>
#include <memory>
#include <atomic>
#include <condition_variable>
#include "LoginSession.h"
#include "ConnectInstance.h"
#include "ConfigLoader.h"
#include "CallbackManager.h"
#include "LocalPlayer.h"
#include "NetherNetConnectInstance.h"
#include "Packets/SubChunkClient.h"   // dropExistingConnection 内联调用 SubChunkClient::ClearBlockCache

class ClientInstance
{
public:
    ClientInstance() = default;   // 用类内初始化 + LocalPlayer 默认构造,不需要 memset
    ~ClientInstance() { disconnect(); }

    // 完整登录证书链是可直接重放的凭据材料，**不再原样打印**（S26）。
    // 只输出长度作为对齐日志的指纹；需要原文时用 --logger 之外的受控取证手段。
    static void PrintChainSummary(const char* where, const std::string& chain) {
        std::cout << "[ClientInstance] " << where << " login chain: "
                  << chain.size() << " bytes (content redacted)" << std::endl;
    }

    // === RakNet 路径 ===
    // session: 已完成登录的产物,所有权移交进来
    void startUp(LoginSession session, std::string server_ip, int server_port) {
        if (Params::logger)
            PrintChainSummary("startUp", session.chain);
        if (!session.valid()) {
            LOG(LOG_ERROR, "[ClientInstance] startUp - Invalid login session");
            return;
        }
        m_session_info = std::move(session);
        // 新连接开始前清空本地玩家状态：否则上一局的 position / EntityRuntimeID / inputData
        // 会被插件（PythonAPI 的状态查询、runLoopAuthInput）当成本局数据读走。
        m_localPlayer->Reset();
        m_everInGame.store(false, std::memory_order_release);   // 新会话重新计「是否进过游戏」
        ResetAutoKeepAlive();                                   // 新会话：命令窗口清零、交还自动心跳

        LOG(LOG_NETWORK, "[ClientInstance] Creating RakNet connection to ",
            server_ip, ":", server_port);

        dropExistingConnection("startUp");

        // S21：创建与发布分两步 —— 先在锁外构造，再在 m_connection_mutex 内赋值。
        // 同文件所有读取（getInstance / getInstanceShared / IsAlive / dropExistingConnection）
        // 都持同一把锁；锁外写 shared_ptr 与它们并发是数据竞争（引用计数错乱→双析构）。
        std::shared_ptr<ConnectInstance> connection = std::make_shared<ConnectInstance>(
            m_session_info.chain,
            m_session_info.skinJwt,
            server_ip, server_port,
            m_session_info.getECKey(),   // 借用,LoginSession 仍是所有者
            this);
        {
            std::lock_guard<std::mutex> lk(m_connection_mutex);
            m_connection = connection;
        }

        SocketInitialize();

        if (Params::disout) {
            connection->setDisconnectExit();
        }
        connection->Connect();
    }

    // === NetherNet 路径(暂时保留旧逻辑,回头再迁) ===
    void startUp_NetherNet(LoginSession session,
        std::string host_nethernet_id,
        std::string from_nethernet_id,
        std::string md5_token_b64,
        std::string signaling_ip,
        int signaling_port,
        uint32_t user_id,
        std::string signaling_seed_b64 = std::string(),
        std::string signaling_ticket_b64 = std::string())
    {
        if (!session.valid()) {
            LOG(LOG_ERROR, "[ClientInstance] startUp_NetherNet - Invalid login session");
            return;
        }
        if(Params::logger)
            PrintChainSummary("startUp_NetherNet", session.chain);
        m_session_info = std::move(session);
        // 同上：新连接开始前清空本地玩家状态
        m_localPlayer->Reset();
        m_everInGame.store(false, std::memory_order_release);   // 新会话重新计「是否进过游戏」
        ResetAutoKeepAlive();                                   // 新会话：命令窗口清零、交还自动心跳

        LOG(LOG_NETWORK, "[ClientInstance] Creating NetherNet connection: signaling=",
            signaling_ip, ":", signaling_port,
            ", host_nid=", host_nethernet_id);

        dropExistingConnection("startUp_NetherNet");

        std::shared_ptr<NetherNetConnectInstance> connection = std::make_shared<NetherNetConnectInstance>(
            m_session_info.chain,
            m_session_info.skinJwt,
            host_nethernet_id, from_nethernet_id, md5_token_b64,
            signaling_ip, signaling_port, user_id,
            std::move(signaling_seed_b64), std::move(signaling_ticket_b64),
            m_session_info.getECKey(),
            this);
        {
            std::lock_guard<std::mutex> lk(m_connection_mutex);
            m_connection = connection;
        }

        SocketInitialize();

        if (Params::disout) {
            connection->setDisconnectExit();
        }
        connection->Connect();
    }

    void disconnect() {
        // 串行化：disconnect() 可能被 Python 线程（engine.disconnect / _client.delete）
        // 与主线程（~ClientInstance）并发调用，而它内部要 join 同一个 std::thread、
        // 并读写同一个 shared_ptr。两个线程同时 join 是未定义行为。
        std::lock_guard<std::mutex> lk(m_lifecycle_mutex);
        disconnectLocked();
    }

    // 退出游戏：模拟一次**完整的客户端离服流程**（区别于 disconnect() 的「就地拆线」）。
    // ⚠ 本函数**不**退出进程、**不**结束事件循环：它只把「游戏连接」这一层收干净，
    bool quitGame(const std::string& message, int flushTimeoutMs);

    void BaseTick();
    void StartTick();
    void SetTickHandle(std::function<void(ClientInstance*)>);

    // 离服事件钩子：quitGame() 在**拆线之前**回调一次（message, ok），供上层
    // ⚠ 线程安全（崩溃面审查补）：注册发生在**收包线程**（onStartGame 内），
    void SetQuitGameHandle(std::function<void(const std::string&, bool)> handel) {
        std::lock_guard<std::mutex> lk(m_quitHookMutex);
        m_quitGameHandel = std::move(handel);
    }

    // quitGame 内用：取钩子的**副本**（锁内拷贝；回调在锁外执行，避免与
    // SetQuitGameHandle 形成自锁，也避免「回调里又调 quitGame」时反复持锁）。
    std::function<void(const std::string&, bool)> takeQuitGameHandle() {
        std::lock_guard<std::mutex> lk(m_quitHookMutex);
        return m_quitGameHandel;
    }

    LocalPlayer* getLocalPlayer() { return m_localPlayer.get(); }

    // 热路径用的连接裸指针。安全前提（二者必居其一）：调用方是 BaseTick 线程
    // **在 Py_BEGIN_ALLOW_THREADS 区间内禁止使用**，那种场景改用 g_connection_snapshot()。
    ConnectInstance* getInstance() const {
        std::lock_guard<std::mutex> lk(m_connection_mutex);
        return m_connection.get();
    }

    // 取连接对象的一份 shared_ptr 快照。用于任何「释放 GIL 之后仍要访问连接」的场景：
    // 持快照期间对象不会被析构（ConnectInstance 的两个工作线程也各持一份
    // shared_from_this()，见其头文件的线程生命周期契约）。
    std::shared_ptr<ConnectInstance> getInstanceShared() const {
        std::lock_guard<std::mutex> lk(m_connection_mutex);
        return m_connection;
    }

    EVP_PKEY* getECKey()       const { return m_session_info.getECKey(); }

    // Tick 计数器供 PlayerAuthInput / MovePlayer 的 Tick 字段使用，由 BaseTick
    // 线程写、插件线程（engine.cpp 的 move()）读 —— 必须是原子类型，否则是
    // 跨线程非同步读写（形式上 UB，且编译器有权把读值缓存到寄存器）。
    unsigned __int64 getTick() const { return Tick.load(std::memory_order_relaxed); }
    // 等 tick 真正推进 n 次（条件变量，不睡固定时长）。返回实际推进数；断开或超时提前返回。
    // 调用方建议持 Lease（本函数不自持，对象可能在等待期间退役）。
    unsigned long long waitTicks(unsigned long long n, int timeout_ms = 4000);

    // **已整体删除** —— MSPT 只保留服务端计算（1000 / 服务端 TPS，见 NeoLib 的

    // 跨线程：写侧是收包线程（onStartGame）与 Python 线程（enable/disable_auto_auth_input），
    void SetSourceAuthInput(bool source) {
        std::lock_guard<std::mutex> lk(m_keepAliveMutex);
        m_autoKeepAliveOwned.store(false, std::memory_order_release);
        if (!source) {
            // 任何途径关掉心跳 → 同时封死自动保活，防止命令爆发时又被拉起来。
            m_autoKeepAliveBlocked.store(true, std::memory_order_release);
            m_source_auth_input.store(false, std::memory_order_release);
            return;
        }
        // ★ 插件显式禁用后，飞行/登录/自动保活**都不许**把心跳拉回来 ★
        // 否则导入时 fly_enable、onStartGame 这类内部调用会把它重开，每帧带上
        // 玩家下坠位置，服务端认可后就越掉越远。只有 Python 的
        // enable_auth_input()（走 EnableAuthInputExplicit）能解除。
        if (m_autoKeepAliveBlocked.load(std::memory_order_relaxed)) return;
        m_source_auth_input.store(true, std::memory_order_release);
    }
    // 只有 Python engine.enable_auth_input() 用：解除「插件禁用」并真的打开心跳。
    void EnableAuthInputExplicit() {
        std::lock_guard<std::mutex> lk(m_keepAliveMutex);
        m_autoKeepAliveOwned.store(false, std::memory_order_release);
        m_autoKeepAliveBlocked.store(false, std::memory_order_release);
        m_source_auth_input.store(true, std::memory_order_release);
    }
    bool GetSourceAuthInput() const {
        return m_source_auth_input.load(std::memory_order_acquire);
    }

    // ---- 自动保活：命令爆发后自动打开 PlayerAuthInput 心跳 ----
    // 不来、机器人被判定卡顿甚至踢下线。命令本身是「客户端 -> 服务端」单向包，不能替代
    void NoteCommandSent();
    // 批量版本：一次入账 count 条命令（settingscommand_batch 走一次 WriteFramedBatch
    // 提交上千帧时，逐条调用等于上千次原子 RMW + 上千次时间戳读取，纯浪费）。
    // 语义与连续调用 count 次 NoteCommandSent 完全等价（同一窗口、同一次 lastCommandMs）。
    void NoteCommandSentBulk(uint32_t count);
    void TickAutoKeepAlive();
    void ResetAutoKeepAlive();
    void markDisconnected() { m_is_disconnect = true; m_tickCv.notify_all(); }
    // 只读访问：传输层丢失分支据此判断「Disconnect(5) 应用层路径是否已处理过本会话」，
    // 避免 on_disconnect 事件重复派发。
    bool isDisconnected() const { return m_is_disconnect.load(std::memory_order_acquire); }

    // 连接存活判据（A5）。与 LocalPlayer 的 *Available 标志**完全无关**：
    // positionAvailable == false 既可能是「刚写过坐标（本地预测）」，也可能是断线，
    // 用它当存活信号会把正常路径误判成 bad_packet 断线。这里只看连接对象与断线流程。
    bool IsAlive() const {
        std::lock_guard<std::mutex> lk(m_connection_mutex);
        return m_connection != nullptr && !m_is_disconnect.load(std::memory_order_acquire);
    }

    // 「本会话是否已经进过游戏」（B4）。用于把「未就绪」拆成两种可区分的错误：
    void MarkInGame() { m_everInGame.store(true, std::memory_order_release); }
    bool WasInGameThisSession() const { return m_everInGame.load(std::memory_order_acquire); }

    void respawn() {
        // 判空：断开后连接为 nullptr。原实现三处 WritePacket 都直接解引用 →
        // ⚠ 用 getInstanceShared() 而不是 getInstance()：后者只在 m_connection_mutex
        std::shared_ptr<ConnectInstance> conn = getInstanceShared();
        if (!conn) {
            LOG(LOG_WARN, "[ClientInstance] respawn() ignored: connection is closed");
            return;
        }
        // 本地玩家同样可能为空（未收到 StartGame 就调用 respawn），
        // 原实现对 getLocalPlayer()->EntityRuntimeID 连续裸读两次（跨线程数据竞争）。
        LocalPlayer* lp = getLocalPlayer();
        if (!lp) {
            LOG(LOG_WARN, "[ClientInstance] respawn() ignored: local player not ready");
            return;
        }
        // 一次加锁取运行 id，两个包复用同一个值：分开取会在中途被 StartGame 改写，
        // 于是 Respawn 与 PlayerAction 指向不同实体，服务端把后者当未知实体丢弃。
        const int64_t runtimeID = lp->GetEntityRuntimeIDDirect();
        Respawn res{};
        res.Position = Vec3();
        res.State = 2;
        res.EntityRuntimeID = runtimeID;
        conn->WritePacket(res);

        PlayerAction pa{};
        pa.EntityRuntimeID = runtimeID;
        // ⚠ 这两个数值是**补偿值**，不是随手写的常量：PlayerAction 的 action / face 在协议里是
        // 现在 Serializ 已按协议改成 zigzag，所以这里必须改成「真实值」，
        pa.ActionType = 7;    // PlayerActionRespawn（协议 JSON 的 Action 映射）
        pa.BlockFace = -1;    // respawn 约定用 -1（对应改动前的 LEB128 字节 0x01）
        conn->WritePacket(pa);

        // ⚠ 这里原本还硬编码发一个 { 0xb8,0x02,0x04,0x00 }，即
        // （完整说明见 _comment_backup 同名文件）
    }

    // 把「本地玩家状态」交给发送方，并回答「这次写会不会被发出」（B6）。
    // 两种模式的语义差别必须由返回值说清楚，否则插件无法判断写完到底发没发：
    bool updateLocalPlayerStateOnServer() {
        if (m_source_auth_input.load(std::memory_order_acquire)) {
            return true;
        }
        if (TickHandel == nullptr) {
            return false;
        }
        TickHandel(this);
        return true;
    }

    // ── 生命周期租约（跨 GIL 释放区间保活）────────────────────────────────
    // * 租约必须与「拿到指针」同一步完成（ClientInstance::acquireLease 或
    static constexpr int kLeaseRetiring = 0x40000000;

    class Lease {
    public:
        Lease() = default;
        Lease(Lease&& other) noexcept : m_inst(other.m_inst) { other.m_inst = nullptr; }
        Lease& operator=(Lease&& other) noexcept {
            if (this != &other) { release(); m_inst = other.m_inst; other.m_inst = nullptr; }
            return *this;
        }
        Lease(const Lease&) = delete;
        Lease& operator=(const Lease&) = delete;
        ~Lease() { release(); }

        ClientInstance* get() const { return m_inst; }
        ClientInstance* operator->() const { return m_inst; }
        explicit operator bool() const { return m_inst != nullptr; }

    private:
        friend class ClientInstance;
        explicit Lease(ClientInstance* inst) : m_inst(inst) {}
        void release() {
            ClientInstance* inst = m_inst;
            if (inst == nullptr) return;
            m_inst = nullptr;
            // 归还：若此前已 retire 且这是最后一个在飞租约，由本线程完成析构。
            if (inst->m_leaseState.fetch_sub(1, std::memory_order_acq_rel) ==
                (kLeaseRetiring | 1)) {
                delete inst;
            }
        }
        ClientInstance* m_inst = nullptr;
    };

    // 取一个租约；对象已进入退役流程时返回空租约（调用方按「未就绪」处理）。
    Lease acquireLease() {
        const int prev = m_leaseState.fetch_add(1, std::memory_order_acq_rel);
        if (prev & kLeaseRetiring) {
            m_leaseState.fetch_sub(1, std::memory_order_acq_rel);
            return Lease();
        }
        return Lease(this);
    }

    // 退役：此后不再发放新租约。无在飞租约时立即析构，否则推迟到最后一个归还者。
    // 只允许 g_client_uninstall() 在**已把全局指针摘空之后**调用。
    void retireSelf() {
        const int prev = m_leaseState.fetch_or(kLeaseRetiring, std::memory_order_acq_rel);
        if ((prev & ~kLeaseRetiring) == 0) delete this;
    }

private:
    // 断开流程（调用方须持 m_lifecycle_mutex）。四步顺序不能交换：
    // ⓪ 清空 LocalPlayer 快照（纯状态清理，不参与顺序约束）；
    void disconnectLocked();

    // 重复 startUp 的保护：旧连接必须走**完整断线流程**再释放引用。
    void dropExistingConnection(const char* where) {
        // 与 disconnect() 同锁：串行化并发的 startUp/disconnect，保证 join 的唯一性。
        std::lock_guard<std::mutex> lifecycle_lk(m_lifecycle_mutex);
        if (!m_connection) return;
        LOG(LOG_WARN, "[ClientInstance] ", where,
            " called while a connection is still alive - disconnecting the old one first");
        // LocalPlayer 已由 startUp/startUp_NetherNet 调用方提前 Reset，不重复。
        SubChunkClient::ClearBlockCache();
        m_connection->Disconnect();
        // join 旧 tick：必须在释放连接对象之前（同 disconnectLocked ③）。
        if (m_baseTick.joinable()) {
            m_baseTick.join();
        }
        {
            std::lock_guard<std::mutex> conn_lk(m_connection_mutex);
            m_connection->clearClientInstance();
            m_connection.reset();
        }
        // 为即将建立的新连接复位断线标志（disconnectLocked 之后不再建连接，故无需此步）：
        // 否则新连接的 BaseTick 在循环顶立即退出。
        m_is_disconnect.store(false, std::memory_order_release);
    }

    void SocketInitialize() {
        // 取一份 shared_ptr 快照：本函数执行期间连接对象不会被 disconnect 释放，
        // 也不与 m_connection 的写入形成无同步读写（S21）。
        std::shared_ptr<ConnectInstance> connection = getInstanceShared();
        if (!connection) {
            LOG(LOG_WARN, "[ClientInstance] SocketInitialize skipped: connection is null");
            return;
        }
        LOG(LOG_INFO, "[ClientInstance] SocketInitialize - Registering packet callbacks");
        connection->RegisterReceiveCallBack(IDNetworkSettings, CallbackManager::onNetworkSetting);
        connection->RegisterReceiveCallBack(IDServerToClientHandshake, CallbackManager::onServerToClientHandshake);
        connection->RegisterReceiveCallBack(IDPlayStatus, CallbackManager::onPlayStatus);
        // 进服序列的两步（本轮补齐）：ResourcePackStack 只做事实透出；
        // ItemRegistry 是「世界开始加载」的触发点，收到后回 ServerboundLoadingScreen(start)。
        // 这两步与后面的 ChunkRadiusUpdated 一起构成不可选的进服状态机，故不放在开关后面。
        connection->RegisterReceiveCallBack(IDResourcePackStack, CallbackManager::onResourcePackStack);
        connection->RegisterReceiveCallBack(IDResourcePacksInfo, CallbackManager::onResourcePacksInfo);
        connection->RegisterReceiveCallBack(IDDisconnect, CallbackManager::onDisconnect);
        connection->RegisterReceiveCallBack(IDItemComponent, CallbackManager::onItemRegistry);
        connection->RegisterReceiveCallBack(IDStartGame, CallbackManager::onStartGame);
        connection->RegisterReceiveCallBack(IDPyRpc, CallbackManager::onPyRpc);
        connection->RegisterReceiveCallBack(IDContainerOpen, CallbackManager::onContainerOpen);
        connection->RegisterReceiveCallBack(IDContainerClose, CallbackManager::onContainerClose);
        connection->RegisterReceiveCallBack(IDInventoryContent, CallbackManager::onInventoryContent);
        // InventorySlot(50)：单格改动（清背包/拾取/其它玩家动容器）。不接这条，
        // 窗口镜像只在开窗时刷新一次，实测会出现「背包已空却报 36 格全满」。
        connection->RegisterReceiveCallBack(IDInventorySlot, CallbackManager::onInventorySlot);
        // PlayerHotBar(48)：服务端回执/校正当前选中槽。setHeldItem 等这条确认后
        // 才继续发 /enchant，否则附魔可能仍落在旧槽上（实测下界合金剑打到同箱的剑）。
        connection->RegisterReceiveCallBack(IDPlayerHotBar, CallbackManager::onPlayerHotBar);
        // Event(65)：常加载 add/remove 的唯一回执通道（该命令没有 CommandOutput）。
        // 底层解析成计数，Python 用 engine.ev65Counts() 读取。
        connection->RegisterReceiveCallBack(IDEvent, CallbackManager::onEvent);
        // InventoryTransaction(30)：捡起/丢弃/交换的物品变更只走这条，镜像靠它刷新。
        connection->RegisterReceiveCallBack(IDInventoryTransaction, CallbackManager::onInventoryTransaction);
        // UpdateBlock(21)：单格方块改动。不接这条，机器人进服之后才放下的箱子/铁砧
        // 在子区块缓存里永远被当成空气，扫描不到。
        connection->RegisterReceiveCallBack(IDUpdateBlock, CallbackManager::onUpdateBlock);
        // UpdateSubChunkBlocks(172)：子区块批量方块变化（服务端只发给**非放置者**）。
        // 玩家在机器人面前新放的箱子/潜影盒走这条包；不接就永远扫不到，.开箱 会去开旧箱子。
        connection->RegisterReceiveCallBack(IDUpdateSubChunkBlocks, CallbackManager::onUpdateSubChunkBlocks);
        // DropItemFromHotBar / RenameItemWithAnvil 发完 ItemStackRequest(147) 后必须收到
        // ItemStackResponse(148) 才能回配对并同步背包镜像 —— 缺这条注册，两个 API 会在
        // 3 秒后以 "timeout in getting item stack response" 失败。
        connection->RegisterReceiveCallBack(IDItemStackResponse, CallbackManager::onItemStackResponse);
        connection->RegisterReceiveCallBack(IDBlockActorData, CallbackManager::onBlockActorData);
        connection->RegisterReceiveCallBack(IDSubChunk, CallbackManager::onSubChunk);
        // 能读到方块实体 NBT（命令块 Command 字段、容器内容、告示牌文字）的路径 ——
        // 没有独立的「读方块 NBT」包。消费方：StructureRequestManager
        // （PlaceCommandBlock 的回读校验 + 重试，以及 RequestStructure 的对外 API）。
        connection->RegisterReceiveCallBack(IDStructureTemplateDataResponse, CallbackManager::onStructureTemplateDataResponse);
        // LevelChunk(58) 解析出 blob 哈希 -> 回 ClientCacheBlobStatus(135) 请求缺失 blob。
        connection->RegisterReceiveCallBack(IDLevelChunk, CallbackManager::onLevelChunk);
        // ClientCacheMissResponse(136)：135 的应答，携带子区块 blob 本体。
        connection->RegisterReceiveCallBack(IDClientCacheMissResponse, CallbackManager::onClientCacheMissResponse);
        // SetLocalPlayerAsInitialised(113) 入站：我方是这一包的发送方，这里注册只为观察。
        connection->RegisterReceiveCallBack(IDSetLocalPlayerAsInitialised, CallbackManager::onSetLocalPlayerAsInitialised);
        if (Params::extra_callbacks) {
            // 以下回调为本次恢复的注册（--no-extra-callbacks 可关闭）
            connection->RegisterReceiveCallBack(IDText, CallbackManager::onText);
            connection->RegisterReceiveCallBack(IDAddPlayer, CallbackManager::onAddPlayer);
            connection->RegisterReceiveCallBack(IDPlayerList, CallbackManager::onPlayerList);
            connection->RegisterReceiveCallBack(IDDeathInfo, CallbackManager::onDeathInfo);
            connection->RegisterReceiveCallBack(IDCommandOutput, CallbackManager::onIDCommandOutput);
            // Old protocol mapping: IDMoveActorDelta was ID 81 in older Bedrock versions
            connection->RegisterReceiveCallBack(IDRespawn, CallbackManager::onIDRespawn);
        }
        connection->RegisterReceiveCallBack(IDMovePlayer, CallbackManager::onIDMovePlayer);
        connection->RegisterReceiveCallBack(IDCorrectPlayerMovePrediction, CallbackManager::onIDCorrectPlayerMovePrediction);

        // 以下为「原生状态填充」注册（无条件，neolib 正确性依赖它们）。
        // 改造前 neolib 的查询类 API 全部走一个从未被加载的 neomega DLL，
        // 恒返回 0/nullptr；这些回调提供其真实数据源。
        connection->RegisterReceiveCallBack(IDUpdateAbilities, CallbackManager::onUpdateAbilities);
        connection->RegisterReceiveCallBack(IDUpdateAttributes, CallbackManager::onUpdateAttributes);
        // SetActorData(39)：实体元数据。是 neomega access_point.go 判定「这个包是不是
        // 机器人自己」的三个包之一（另两个是 MovePlayer / SetActorMotion），缺失会让
        // 依赖实体旗标（潜行/疾跑/隐形/着火…）的查询恒为默认值。
        connection->RegisterReceiveCallBack(IDSetActorData, CallbackManager::onSetActorData);
        connection->RegisterReceiveCallBack(IDSetPlayerGameType, CallbackManager::onSetPlayerGameType);
        connection->RegisterReceiveCallBack(IDChangeDimension, CallbackManager::onChangeDimension);
        // ChunkRadiusUpdated 由 --extra-callbacks 段移到此处（本轮）：它是进服收尾的两个条件之一
        // （见 CallbackManager::tryFinaliseSpawn），挂在开关后面会让 --no-extra-callbacks 场景
        // 永远收不了尾、服务端一直把该连接当「加载中」。
        connection->RegisterReceiveCallBack(IDChunkRadiusUpdated, CallbackManager::onChunkRadiusUpdated);
        connection->RegisterReceiveCallBack(IDAddActor, CallbackManager::onAddActor);
        connection->RegisterReceiveCallBack(IDRemoveActor, CallbackManager::onRemoveActor);

        // 未注册，等于服务端的血量 / 游戏模式变更被收到即丢弃。
        connection->RegisterReceiveCallBack(IDSetHealth, CallbackManager::onIDSetHealth);
        connection->RegisterReceiveCallBack(IDUpdatePlayerGameType, CallbackManager::onIDUpdatePlayerGameType);

        // 并写一个 double，无副作用；缺了会让 tools.tps() / engine 侧查询恒返回 0。
        connection->RegisterReceiveCallBack(IDSetTime, CallbackManager::onIDSetTime);

        LOG(LOG_INFO, "[ClientInstance] SocketInitialize - All packet callbacks registered");
    }

    // ★ 声明顺序重要：LoginSession 最先声明 -> 最后析构（活最久）；m_connection 在其后
    LoginSession                     m_session_info;
    std::shared_ptr<ConnectInstance> m_connection;
    // m_connection 的读写锁：reset() 与 getInstanceShared() 并发时必须有它。
    // 只保护这一个成员，临界区极短（一次 shared_ptr 引用计数拷贝）。
    mutable std::mutex               m_connection_mutex;
    // 生命周期锁：串行化 disconnect() 与 ~ClientInstance（二者都做 join + reset）。
    // 锁序：先 m_lifecycle_mutex，再 m_connection_mutex，反向不存在。
    std::mutex                       m_lifecycle_mutex;
    std::unique_ptr<LocalPlayer>     m_localPlayer = std::make_unique<LocalPlayer>();

    // 断开标志：由持有 GIL 的 Python 线程 / 主线程写，由 BaseTick 线程读。
    // 非原子的 bool 在这里是跨线程非同步读写（UB）；x86 上虽然几乎不会观察到
    // 撕裂，但编译器可以把它缓存在寄存器里导致 BaseTick 收不到退出信号。
    std::atomic<bool> m_is_disconnect{ false };
    std::atomic<bool> m_source_auth_input{ false };
    // 生命周期租约计数（高位 = 已退役，低 30 位 = 在飞租约数）。见 Lease。
    std::atomic<int> m_leaseState{ 0 };
    // ---- 自动保活状态（见 NoteCommandSent / TickAutoKeepAlive）----
    std::atomic<bool>     m_autoKeepAliveOwned{ false };
    // 插件显式关过心跳（SetSourceAuthInput(false)）后置 true：命令爆发**不再**
    // 自动打开 auth input。导入时命令是每秒几十条的爆发，自动保活会把心跳反复
    // 拉起，每帧都带玩家当前（下坠中）位置，服务端认可后玩家就越掉越远。
    std::atomic<bool>     m_autoKeepAliveBlocked{ false };
    std::atomic<uint64_t> m_cmdWindowStartMs{ 0 };   // 当前统计窗口起点（0 = 无窗口）
    std::atomic<uint32_t> m_cmdCountInWindow{ 0 };
    std::atomic<uint64_t> m_lastCommandMs{ 0 };      // 最后一条命令的 steady_clock 毫秒
    mutable std::mutex    m_keepAliveMutex;
    // 本会话是否已收到 StartGame（见 MarkInGame / WasInGameThisSession）
    std::atomic<bool> m_everInGame{ false };
    std::atomic<unsigned __int64> Tick{ 0 };
    std::mutex              m_tickCvMutex;
    std::condition_variable m_tickCv;   // waitTicks 的唤醒源（BaseTick 每 tick 通知）
    // MSPT 只保留服务端口径（见 NeoLib）。Tick 计数器仍供心跳包与移动包使用。
    std::function<void(ClientInstance*)> TickHandel;
    // 离服事件钩子（见 SetQuitGameHandle）。⚠ 跨线程：注册在收包线程
    // （onStartGame），读在 Python 线程（quitGame）—— std::function 非平凡，
    // 无锁并发读写是数据竞争，故配专用叶子锁 m_quitHookMutex。
    std::function<void(const std::string&, bool)> m_quitGameHandel;
    mutable std::mutex m_quitHookMutex;
    std::thread      m_baseTick;
};

// 全局客户端实例（定义于 application.cpp；engine.cpp 内部也有一份 extern 声明）。
// ⚠ 裸读只在**持有 GIL** 时安全：唯一的销毁路径（engine.disconnect / 重连）也必须
extern ClientInstance* g_client_instance;

// 全局实例三件套：安装 / 取用（同一临界区内完成「读指针 + 加租约」）/ 摘除退役。
// 先读指针再单独加计数是两段式的，中间仍可被摘除并析构 —— 这是本组接口存在的理由。
void g_client_install(ClientInstance* inst);
ClientInstance::Lease g_client_acquire();
void g_client_uninstall();

// 取「当前连接」的 shared_ptr 快照；未连接 / 已断开时返回空。
// 用法（快照必须在 Py_BEGIN_ALLOW_THREADS **之前**取得）：
inline std::shared_ptr<ConnectInstance> g_connection_snapshot() {
    // 本函数会被收包线程调用（不持 GIL），而 engine.disconnect() 可能在 Python 线程
    // 同时销毁实例；「读指针」与「取 getInstanceShared()」之间必须由租约夹住。
    ClientInstance::Lease lease = g_client_acquire();
    if (!lease) return nullptr;
    return lease->getInstanceShared();
}

// engine 各 TU 统一用的入口名。原先是 Python/engine.cpp 与
// 的代价是：将来要在这里加判空/计数/降级，必须记得改两个 TU，漏改就出现
inline std::shared_ptr<ConnectInstance> get_connect_or_null() {
    return g_connection_snapshot();
}
