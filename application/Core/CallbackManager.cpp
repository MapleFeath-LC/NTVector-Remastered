#include "CallbackManager.h"
#include "ClientInstance.h"
#include "CmdRelayText.h"       // 命令方块中继的回显窗口（非聊天类 Text 喂进环形缓冲）
#include "SubChunkClient.h"
#include "PlayStatus.h"
#include "ContainerOpen.h"
#include "ContainerClose.h"
#include "PlayerHotBar.h"       // PlayerHotBar(48)：服务端回执当前选中槽
#include "InventoryContent.h"
#include "InventorySlot.h"      // InventorySlot(50)：单格改动，必须同步窗口镜像
#include "UpdateBlock.h"        // UpdateBlock(21)：单格方块改动，必须同步子区块缓存
#include "Packets/UpdateSubChunkBlocks.h"  // 172：观察者视角的批量方块改动（无根 shim，直接写子目录路径）
#include "BlockActorData.h"
#include "BlockDataStore.h"
#include "StructureRequestManager.h"   // M47：132/133 结构请求配对交付
#include "ServerPacketTrace.h"         // 断线尾注（server_packets.log）
#include "TimeUtils.h"                 // timeutil::NowMs（传送落地时间戳）
#include "PluginManager.h"             // 断线停机：通知 + 3 秒后强制终止插件线程
#include "py_neolib.h"
#include "NeoLib.h"          // Neo* 原生状态写入 API
#include "PlayerList.h"
#include "AddPlayer.h"
#include "RemoveActor.h"
#include "UpdateAbilities.h"
#include "UpdateAttributes.h"
#include "SetActorData.h"      // SetActorData(39)：实体元数据
#include "ActorDataStore.h"    // 元数据累计缓存（本包是增量下发）
#include "SetPlayerGameType.h"
#include "ChunkRadiusUpdated.h"
#include "ChangeDimension.h"
#include "SetTime.h"          // 第 63 轮：服务端 TPS 计算（SetTime(10) 时间戳）
#include "ClientStatePackets.h"  // 第 68 轮：SetHealth(42) / UpdatePlayerGameType(151) / TickSync(23) 解析
#include "PacketCompression.h"  // 第 64 轮：补 None(0xffff) / Snappy(1) 两条压缩算法分支
// 进服序列补齐（本轮新增的两处收发）：
//   ServerboundLoadingScreen —— 加载屏 start/end，ID 312（原 308 是 set_hud，见 PacketBase.h 注释）
//   SetLocalPlayerAsInitialised —— 客户端发出的「已初始化」标志，此前只写了包头（缺字段）
#include "ServerboundLoadingScreen.h"
#include "SetLocalPlayerAsInitialised.h"
#include "OnlineReport.h"     // 进服收尾后通知账号级周期上报开始（首轮 token 刷新）
#include "StartGame.h"
#include "EntityStateStore.h"   // game_state.get_players/get_world 的数据源（此前从未被写入）
#include "BinaryReader.h"
#include "MovePlayer.h"
#include "py_tooldelta_ai_resp.h"
#include "McpRpcHandler.h"     // 框架级 RPC（心跳 / GetStartType / MCP 校验 / uid2id）的原生实现

// 定义在 Python/engine_container.cpp：窗口 0（背包）镜像变化后把「机器人手持」
// 重新广播给其他玩家。/clear、脚本改背包时服务端不会替客户端发装备变化，
// 不重发 MobEquipment 的话别人会一直看到机器人手上拿着已经删掉的物品。
extern void EngineResyncHeldItem();
// 定义在 Python/engine_container.cpp：记录服务端下发的 PlayerHotBar(48) 回执。
// 收包线程调用，内部只写原子量，不碰 GIL。
extern void EngineOnServerHotBar(int slot, bool selectSlot);
// 定义在 Python/engine_container.cpp：解析 Event(65) 包体（常加载 add/remove 回执）。
// 收包线程调用，只写原子量；Python 侧用 engine.ev65Counts() 读结构化计数。
extern void EngineOnEventPacket(const uint8_t* data, size_t n);
#include "GameStartup.h"       // start_game 启动编排（rpc + 插件加载 + 文件监视）的原生实现
#include "Text.h"              // TextPacket(9) 的 VQ 兼容层（结构化 OnTextPacket）
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>   // free（OnPlayerDie 的玩家名快照）
#include <deque>
#include <mutex>
#include <unordered_map>

extern unsigned int MinecraftBedrockProtocolVersion;

// 服务端下发的本地玩家坐标是「眼睛高度」（MovePlayer / Respawn 实测 = 脚位 + 1.62，
// 见 NeoLib 里 entity_feet_y 的说明）。内部状态按原样保存（出站 PlayerAuthInput
// 必须与真实客户端一致），但给插件的事件与日志统一报脚位。
static constexpr float kPlayerEyeHeight = 1.62f;

// 安全取本地玩家：getClientInstance() / getLocalPlayer() 在断线或未初始化时都可能
// 返回 nullptr，调用方拿到 nullptr 时按「数据未就绪」处理。
static LocalPlayer* get_local_player_or_null(ConnectInstance* session) {
    if (!session) return nullptr;
    ClientInstance* ci = session->getClientInstance();
    if (!ci) return nullptr;
    return ci->getLocalPlayer();
}

// TextPacket(9) 的 VQ 兼容层

// std::vector<std::string> -> Python list[str]；失败返回 nullptr（槽位不留空）。
static PyObject* StrVecToList(const std::vector<std::string>& v) {
    PyObject* list = PyList_New((Py_ssize_t)v.size());
    if (!list) return nullptr;
    for (size_t i = 0; i < v.size(); ++i) {
        PyObject* s = PyTextFromUtf8(v[i]);
        if (!s) { Py_DECREF(list); return nullptr; }
        PyList_SetItem(list, (Py_ssize_t)i, s);   // 窃取 s
    }
    return list;
}

// Text 字段快照：跨线程投递用（不含 PacketBase 体，避免整包拷贝）。
struct TextFields {
    uint8_t type = 0;
    bool needs_translation = false;
    std::string source_name, message;
    std::vector<std::string> parameters;
    std::string xuid, platform_chat_id, filtered_message;
};
static TextFields SnapshotText(const Text& rpc) {
    TextFields f;
    f.type = rpc.type;
    f.needs_translation = rpc.needs_translation;
    f.source_name = rpc.source_name;
    f.message = rpc.message;
    f.parameters = rpc.parameters;
    f.xuid = rpc.xuid;
    f.platform_chat_id = rpc.platform_chat_id;
    f.filtered_message = rpc.filtered_message;
    return f;
}

// 构造 proton.py 的 event_data dict（**调用前必须已持 GIL**）。
static PyObject* BuildTextEventDict(const TextFields& rpc) {
    PyObject* d = PyDict_New();
    if (!d) return nullptr;
    bool ok = true;
    auto put = [d, &ok](const char* k, PyObject* v) {
        if (!v) { ok = false; return; }                 // PyDict_SetItemString 不接受 NULL
        if (PyDict_SetItemString(d, k, v) != 0) ok = false;   // 不窃取 v
        Py_DECREF(v);
    };
    put("type",              PyLong_FromLong((long)rpc.type));
    put("needs_translation", PyBool_FromLong(rpc.needs_translation ? 1 : 0));
    put("source_name",       PyTextFromUtf8(rpc.source_name));
    put("message",           PyTextFromUtf8(rpc.message));
    put("parameters",        StrVecToList(rpc.parameters));
    put("xuid",              PyTextFromUtf8(rpc.xuid));
    put("platform_chat_id",  PyTextFromUtf8(rpc.platform_chat_id));
    put("filtered_message",  PyTextFromUtf8(rpc.filtered_message));
    if (!ok) { Py_DECREF(d); return nullptr; }
    return d;
}

// 触发 VQ 兼容层的结构化事件 OnTextPacket（去池线程构造，收包线程零 GIL）。
static void TriggerTextCompatEvents(const Text& rpc) {
    if (engine_no_handlers_fast("OnTextPacket")) return;
    TextFields fields = SnapshotText(rpc);
    PythonEventEngine engine;
    engine.runOnEventPoolAsync([fields]() {
        PyGILState_STATE gstate = PyGILState_Ensure();
        PyObject* ev = BuildTextEventDict(fields);
        if (ev) {
            PyObject* one = PyList_New(1);
            if (one) {
                PyList_SetItem(one, 0, ev);
                PythonEventEngine e;
                e.trigger("OnTextPacket", one);
                Py_DECREF(one);
            } else {
                Py_DECREF(ev);
                PyErr_Clear();
            }
        } else {
            PyErr_Clear();
        }
        PyGILState_Release(gstate);
    });
}

// 有界实体位置缓存

// 单个缓存最多跟踪的实体数。1024 足以覆盖正常视野内的实体/玩家数量
// （Minecraft 默认视野内实体数远低于此），同时把内存钉死在 ~40KB 量级。
static constexpr size_t kMaxTrackedEntities = 1024;

template <typename V>
class BoundedPosCache {
public:
    // 查询。返回 false 表示该 key 之前不存在（调用方应按「首次出现」处理）。
    bool find(int64_t key, V& out) const {
        std::lock_guard<std::mutex> lock(m_mtx);
        auto it = m_map.find(key);
        if (it == m_map.end()) return false;
        out = it->second;
        return true;
    }

    // 写入（不存在则插入并记入淘汰队列）
    void set(int64_t key, const V& value) {
        std::lock_guard<std::mutex> lock(m_mtx);
        auto it = m_map.find(key);
        if (it != m_map.end()) {
            it->second = value;
            return;
        }
        m_map.emplace(key, value);
        m_order.push_back(key);
        evictIfNeededLocked();
    }

    // 显式移除（当前无调用点，留给未来接入实体移除事件时使用）
    void erase(int64_t key) {
        std::lock_guard<std::mutex> lock(m_mtx);
        m_map.erase(key);
    }

    // 单次加锁完成「读 → 调用方改写 → 写回」。
    template <typename Fn>
    void update(int64_t key, Fn&& fn) {
        std::lock_guard<std::mutex> lock(m_mtx);
        auto it = m_map.find(key);
        const bool existed = (it != m_map.end());
        V value{};
        if (existed) value = it->second;
        fn(value, existed);
        if (existed) {
            it->second = value;
            return;
        }
        m_map.emplace(key, value);
        m_order.push_back(key);
        evictIfNeededLocked();
    }

    size_t size() const {
        std::lock_guard<std::mutex> lock(m_mtx);
        return m_map.size();
    }

private:
    // 调用方须持锁
    void evictIfNeededLocked() {
        while (m_map.size() > kMaxTrackedEntities && !m_order.empty()) {
            int64_t oldest = m_order.front();
            m_order.pop_front();
            // 该 key 可能已被 set() 重新插入，不做精确判定：重复条目最多导致一次
            // 多余 erase，而对不存在的 key 做 erase 是安全的 no-op。
            m_map.erase(oldest);
        }
    }

    mutable std::mutex m_mtx;
    std::unordered_map<int64_t, V> m_map;
    std::deque<int64_t> m_order;   // 插入顺序，用于淘汰
};

void CallbackManager::onNetworkSetting(ConnectInstance* m_session, const std::vector<uint8_t>& packet) {
    LOG(LOG_SERVER, "[Callback] onNetworkSetting - Received network settings packet, size: ", packet.size());
    NetworkSettings ns;
    ns.Deserializ(packet);
    Logger::getInstance().log(LOG_INFO, " Compression algorithm: ", ns.CompressionAlgorithm);
    LOG(LOG_NETWORK, "[Callback] Network compression threshold: ", ns.CompressionThreshold);
    // 压缩算法按服务端的 CompressionAlgorithm 选择。四种算法的**线格式互不相同**，
    // 不可混用（契约见 Crypto/PacketCompression.h 头部，由三份外部实现交叉验证）：
// （完整说明见 _comment_backup 同名文件）
    const uint16_t algoId = ns.CompressionAlgorithm;
    std::unique_ptr<ZlibCompress> algo;
    if (algoId == CompressionAlgorithmZlib) {
        LOG(LOG_NETWORK, "[Callback] Using Zlib (raw deflate, per-message) compression");
        algo = std::make_unique<ZlibCompress>();
    }
    else if (algoId == CompressionAlgorithmSnappy) {
        LOG(LOG_NETWORK, "[Callback] Using Snappy compression");
        algo = std::make_unique<SnappyCompress>();
    }
    else if (algoId == CompressionAlgorithmZlibStream) {
        LOG(LOG_NETWORK, "[Callback] Using Zlib Stream (persistent deflate) compression");
        algo = std::make_unique<ZlibStreamCompressor>();
    }
    else if (algoId == CompressionAlgorithmNone) {
        LOG(LOG_NETWORK, "[Callback] Compression disabled (None/0xffff)");
        algo = std::make_unique<NoneCompress>();
    }
    else
    {
        // 兜底：真未知值。保留 Zlib 只是「不崩」——但必须明确报警，且**不**声称已支持。
        LOG(LOG_WARN, "[Callback] Unknown compression algorithm: ", algoId,
            ", falling back to Zlib (packets will likely fail to decode)");
        Logger::getInstance().log(LOG_ERROR, " Unknown compression algorithm.");
        algo = std::make_unique<ZlibCompress>();
    }
    m_session->setCompressionAlgorithm(std::move(algo));
    m_session->setNetworkSettingEnabled(true);
    LOG(LOG_NETWORK, "[Callback] Network settings applied, compression enabled");

    LoginPacket lp;
    // chain/skindata 合计可达数十 KB，且紧接着就不再需要（原代码用后即 assign("") 清空），
    // 因此这里直接 move 走，省掉两次深拷贝。
    lp.chain = std::move(m_session->chain);
    lp.skindata = std::move(m_session->skindata);
    lp.ProtocolVersion = MinecraftBedrockProtocolVersion;
    LOG(LOG_SERVER, "[Callback] Sending LoginPacket with protocol version: ", MinecraftBedrockProtocolVersion);
    m_session->WritePacket(lp);
}

void CallbackManager::onServerToClientHandshake(ConnectInstance* m_session, const std::vector<uint8_t>& packet)
{
    LOG(LOG_SERVER, "[Callback] onServerToClientHandshake - Processing handshake packet, size: ", packet.size());
    ServerToClientHandshake stch;
    stch.Deserializ(packet);
    LOG(LOG_NETWORK, "[Callback] Parsing JWT from handshake");
    string header;
    string payload;
    string signature;
    Easy::split_jwt(stch.JWT, header, payload, signature);
    payload = Easy::base64url_decode_s(payload);
    payload = Base64Cpp::base64_decode(payload);
    header = Easy::base64url_decode_s(header);
    header = Base64Cpp::base64_decode(header);

    Json::Reader reader;
    Json::Value root;
    reader.parse(header, root);
    string x5u = root["x5u"].asString();
    LOG(LOG_NETWORK, "[Callback] Extracted server public key (x5u)");
    root.clear();
    reader.parse(payload, root);

    // salt 必须是 16 字节。原实现直接 `string(base64_decode(...).data(), 16)`：
    // 这两个长度都只是「期望值」，必须实测后再用 —— 载荷来自不可信的握手包。
    std::string salt_raw = Base64Cpp::base64_decode(root["salt"].asString());
    if (salt_raw.size() < 16) {
        LOG(LOG_ERROR, "[Callback] Invalid handshake: salt too short (", salt_raw.size(),
            " bytes, expected >= 16) - dropping packet");
        return;
    }
    string salt = salt_raw.substr(0, 16);
    LOG(LOG_NETWORK, "[Callback] Extracted encryption salt from payload");

    // 公钥解析/装载全部走非致命路径：畸形 x5u 不能让客户端进程直接退出。
    x5u = Easy::convertToPEM(x5u);
    LOG(LOG_NETWORK, "[Callback] Loading server EC public key");
    EVP_PKEY* peer_public_key =
        ECC::wrap_ec_public_key_safe(ECC::load_ec_public_key_from_pem(x5u));
    if (!peer_public_key) {
        LOG(LOG_ERROR, "[Callback] Invalid handshake: cannot load server public key - dropping packet");
        return;
    }

    LOG(LOG_NETWORK, "[Callback] Deriving shared secret via ECDH");
    std::vector<unsigned char> shared_secret;
    if (!ECC::derive_shared_secret_safe(m_session->EC_KEY, peer_public_key, shared_secret)) {
        LOG(LOG_ERROR, "[Callback] ECDH failed - dropping handshake packet");
        EVP_PKEY_free(peer_public_key);
        return;
    }
    // 拿到精确长度后立刻释放对端公钥：随后的 SHA256 只依赖 salt 与共享密钥。
    EVP_PKEY_free(peer_public_key);

    string eckey(shared_secret.begin(), shared_secret.end());
    unsigned char hash[32];
    // 定长 0x40 = 16(salt) + 48(P-384 ECDH 共享密钥)。两者上文都已实测校验/精确得到，
    // 因此这次读取严格落在 (salt + eckey) 的范围内。
    if (salt.size() + eckey.size() != 0x40) {
        LOG(LOG_ERROR, "[Callback] Unexpected (salt + secret) length: ",
            salt.size() + eckey.size(), " - expected 64, dropping packet");
        return;
    }
    // 失败时 hash 未被写入：继续往下走会把栈上未初始化内存当作会话密钥，
    // 之后全链路加解密用垃圾密钥且无任何报错，无法诊断。按握手失败丢包处理，
    // 与本函数其它失败分支的处置一致。
    if (!calculate_sha256((salt + eckey).data(), 0x40, hash)) {
        LOG(LOG_ERROR, "[Callback] Session key derivation failed (SHA256) - dropping packet");
        return;
    }
    m_session->setSessionKey(vector<uint8_t>(hash, hash + 32));
    LOG(LOG_NETWORK, "[Callback] Session key derived (SHA256 of salt + shared secret)");

    m_session->AESInitialize(vector<unsigned char>(hash, hash + 32));
    LOG(LOG_NETWORK, "[Callback] AES encryption initialized");

    ClientToServerHandshake cth;
    LOG(LOG_SERVER, "[Callback] Sending ClientToServerHandshake response");
    m_session->WritePacket(cth);
    LOG(LOG_NETWORK, "[Callback] Handshake completed, secure channel established");

}

void CallbackManager::onPlayStatus(ConnectInstance* m_session, const std::vector<uint8_t>& packet)
{
    LOG(LOG_SERVER, "[Callback] onPlayStatus - Received play status packet, size: ", packet.size());
    PlayStatus ps;
    ps.Deserializ(packet);
    // 0=LoginSuccess、3=PlayerSpawn 都是正常登录状态；按 WARN 记会在每次进服
    // 刷出两条「假异常」，把真正的告警淹掉。只有其它值才保留 WARN（下面按失败处理）。
    LOG((ps.Status == 0 || ps.Status == 3) ? LOG_SERVER : LOG_WARN,
        "[Callback] PlayStatus value: ", ps.Status);
    // Minecraft PlayStatus: 0=LoginSuccess, 1=FailedClientOutdated, 2=FailedServerOutdated,
    if (ps.Status == 3) {
        LOG(LOG_SERVER, "[Callback] PlayStatus=PlayerSpawn - recording spawn status, "
            "awaiting ChunkRadiusUpdated before finalising spawn");
        m_session->spawnStatusSeen.store(true, std::memory_order_relaxed);
        PythonEventEngine engine;
        engine.trigger("on_play_status", ps.Status);
        tryFinaliseSpawn(m_session);
        return;
    }
    if (ps.Status != 0) {
        LOG(LOG_ERROR, "[Callback] PlayStatus indicates failure (", ps.Status, "), server will disconnect");
        PythonEventEngine engine;
        engine.trigger("on_play_status", ps.Status);
        return;
    }
    ClientCacheStatus cth;
    cth.Enabled = true;
    LOG(LOG_SERVER, "[Callback] Sending ClientCacheStatus (Enabled=true)");
    m_session->WritePacket(cth);
    PythonEventEngine engine;
    engine.trigger("on_play_status", ps.Status);
}

// ResourcePackStack（包 ID 7，服务端 -> 客户端）
void CallbackManager::onResourcePackStack(ConnectInstance*, const std::vector<uint8_t>& packet)
{
    LOG(LOG_SERVER, "[Callback] onResourcePackStack - resource pack stack received (",
        packet.size(), " bytes); responses 3(all packs)/4(completed) were sent at "
        "ResourcePacksInfo, awaiting StartGame");
}

// ItemRegistry（包 ID 162，服务端 -> 客户端；本工程的 ID 宏沿用旧名 IDItemComponent）
// 客户端收到它之后回 RequestChunkRadius，并**必须**发 ServerboundLoadingScreen(Start)。
void CallbackManager::onItemRegistry(ConnectInstance* m_session, const std::vector<uint8_t>& packet)
{
    if (!m_session) return;
    LOG(LOG_SERVER, "[Callback] onItemRegistry - item registry received (", packet.size(),
        " bytes), sending ServerboundLoadingScreen(start)");
    ServerboundLoadingScreen startScreen;
    startScreen.Type = ServerboundLoadingScreen::LoadingScreenTypeStart;
    m_session->WritePacket(startScreen);
}

// SetLocalPlayerAsInitialised（包 ID 113）入站包装。
void CallbackManager::onSetLocalPlayerAsInitialised(ConnectInstance* m_session, const std::vector<uint8_t>& packet)
{
    SetLocalPlayerAsInitialised initPkt;
    initPkt.Deserializ(packet);
    LOG(LOG_SERVER, "[Callback] onSetLocalPlayerAsInitialised - runtimeID=", initPkt.EntityRuntimeID);
}

// 进服收尾。两件事都到齐后各发一次：
// 发送顺序与 PB/FFM 一致（先 end 再 initialised，见 conn.go:1406-1410）。
void CallbackManager::tryFinaliseSpawn(ConnectInstance* m_session)
{
    if (!m_session) return;
    if (!m_session->spawnStatusSeen.load(std::memory_order_relaxed)) return;
    if (!m_session->chunkRadiusSeen.load(std::memory_order_relaxed)) return;
    // 抢「未收尾 -> 收尾中」的那一次；抢不到说明已经发过。
    if (m_session->spawnFinalised.exchange(true, std::memory_order_relaxed)) return;

    LocalPlayer* lp = get_local_player_or_null(m_session);
    if (!lp) {
        // 收尾条件已成立却拿不到本地玩家（异常断线窗口）。回滚标志让后续包再试一次，
        // 否则这一步会被永久跳过、服务端一直保持「加载中」。
        LOG(LOG_ERROR, "[Callback] tryFinaliseSpawn: local player not ready, will retry on next packet");
        m_session->spawnFinalised.store(false, std::memory_order_relaxed);
        return;
    }

    ServerboundLoadingScreen endScreen;
    endScreen.Type = ServerboundLoadingScreen::LoadingScreenTypeEnd;
    m_session->WritePacket(endScreen);

    SetLocalPlayerAsInitialised initPkt;
    initPkt.EntityRuntimeID = static_cast<uint64_t>(lp->EntityRuntimeID);
    m_session->WritePacket(initPkt);

    LOG(LOG_SERVER, "[Callback] Client spawn finalised: ServerboundLoadingScreen(end) + "
        "SetLocalPlayerAsInitialised(runtimeID=", lp->EntityRuntimeID, ")");

    // 插件加载时机（2.8.0）：从 onStartGame 移到这里。
    GameStartup::FinaliseSpawnPlugins();

    // 游戏开始（进服收尾完成）：在线 token 刷新/上报线程从这里开始跑首轮。
    OnlineReport::NotifyGameStarted();
}

void CallbackManager::onResourcePacksInfo(ConnectInstance* m_session, const std::vector<uint8_t>& packet)
{
    LOG(LOG_SERVER, "[Callback] onResourcePacksInfo - Received resource packs info, size: ", packet.size());
    ResourcePackClientResponse cth;
    cth.Response = 0x03;
    LOG(LOG_SERVER, "[Callback] Sending ResourcePackClientResponse (Response=0x03 - Have all packs)");
    m_session->WritePacket(cth);
    ResourcePackClientResponse cth2;
    cth2.Response = 0x04;
    LOG(LOG_SERVER, "[Callback] Sending ResourcePackClientResponse (Response=0x04 - Completed)");
    m_session->WritePacket(cth2);
    PythonEventEngine engine;
    engine.trigger("on_resource_packs_info", 0);
}

void CallbackManager::onStartGame(ConnectInstance* m_session, const std::vector<uint8_t>& packet)
{
    LOG(LOG_SERVER, "[Callback] onStartGame - Received start game packet, size: ", packet.size());
    StartGame sg;
    sg.Deserializ(packet);
    // 原生状态：填充 EntityStateStore 的世界快照（Python `game_state.get_world()` 的数据源）。
    // 此前 StoreWorld 零调用点 ⇒ get_world() 恒返回 None（有实现但未接线）。
    EntityStateStore::StoreWorld(sg);
    Params::PlayerEntityID = ~sg.playerEntityID >> 1;
    // 账号级周期上报（get-currency-online / authentication/update + token 刷新）
    OnlineReport::NotifyGameStarted();
    // 判空：客户端实例/本地玩家在异常断线时可能为 nullptr
    LocalPlayer* localPlayer = get_local_player_or_null(m_session);
    ClientInstance* ci = m_session ? m_session->getClientInstance() : nullptr;
    if (!localPlayer || !ci) {
        LOG(LOG_ERROR, "[Callback] onStartGame: client instance not ready, abort start game");
        return;
    }
    // 加锁直写（不置可用性标志，语义与旧裸写一致；消除与 GetSnapshot 的数据竞争）
    localPlayer->SetPositionDirect(sg.PlayerPosition);
    localPlayer->SetEntityRuntimeIDDirect(sg.EntityRuntimeID);
    ci->MarkInGame();   // B4：本会话已进过游戏（未就绪错误据此区分「从未就绪 / 掉线」）
    LOG(LOG_INFO, "[Callback] Player Entity ID assigned: ", sg.playerEntityID);

    // 原生状态：本地玩家标识 / 初始位置 / 游戏模式 / 客户端版本。
    // neolib.get_client_runtime_id、get_client_game_mode、get_client_version、
    // tooldelta.get_bot_version / get_bot_unique_id 均依赖这里。
    NeoSetLocalPlayerIds(sg.EntityRuntimeID, (int64_t)Params::PlayerEntityID);
    NeoSetLocalPlayerPos(sg.PlayerPosition.x, sg.PlayerPosition.y, sg.PlayerPosition.z, -1);
    NeoSetLocalPlayerRot(sg.Yaw, sg.Pitch, sg.Yaw);
    NeoSetLocalPlayerGameMode(sg.gamemode);
    NeoSetLocalPlayerClientVersion((int32_t)MinecraftBedrockProtocolVersion);

    // 机器人名字：neomega 的 BotName 字段（neolib.get_client_maintained_bot_basic_info /
    NeoSetLocalPlayerName(Params::DisplayName.c_str());

    NeteaseJson nj;
    nj.Unknow = true;
    string json;
    Json::Value root;
    Json::FastWriter fw;
    root["eventName"] = "LOGIN_UID";
    root["resid"] = "";
    root["uid"] = Params::UserID;
    nj.Json = fw.write(root);

    if (Params::AutoAuthInput) {
        ci->SetSourceAuthInput(true);
    }
    // A3：AutoAuthInput 保持**默认关闭**（--auto_auth_input 或 enable_auth_input() 才开）。
    // 否则飞行标志与 MoveVector 没有任何载体。
    if (Params::fly_enabled && !ci->GetSourceAuthInput()) {
        ci->SetSourceAuthInput(true);
        Params::fly_heartbeat_owned = !Params::AutoAuthInput;
    }
    // 离服事件钩子（本轮新增）：把 ClientInstance::quitGame 的「拆线前通知」
    ci->SetQuitGameHandle([](const std::string& message, bool ok) {
        PythonEventEngine engine;
        engine.trigger("on_quit_game", message, ok);
    });
    ci->SetTickHandle(runLoopAuthInput);
    ci->StartTick();

    LOG(LOG_SERVER, "[Callback] Sending NeteaseJson LOGIN_UID event");
    m_session->WritePacket(nj);
    RequestChunkRadius rcr;
    rcr.ChunkRadius = 6;
    rcr.MaxChunkRadius = 12;
    LOG(LOG_SERVER, "[Callback] Sending RequestChunkRadius (Chunk=6, Max=12)");
    if (!Params::Params::RequestChunkRadius) {
        m_session->WritePacket(rcr);
    }

    RequestAbility ra;
    ra.ability = 2;       // doors_and_switches（沿用原 unknown 的数值）
    ra.valueType = 2;     // float（沿用原 unknown2；服务端据此读 float_val）
    ra.boolValue = false;
    ra.floatValue = 0.0f; // 沿用原 unknown3
    m_session->WritePacket(ra);
    // TickSync(23) 已被官方废弃（上游 8ef198d3 同步删除发送），不再发送。
    // 真身 `_on_start_game` 六步：两条 rpc + proton.init() + load_all_plugins()
    // ⚠ 接管后**不得**再派发 `start_game`：Python 侧 `_on_start_game` 会重复发 rpc、
    if (GameStartup::HandleStartGame(m_session)) {
        LOG(LOG_INFO, "[Callback] Game started successfully!");
        return;
    }
    // 未接管（本进程关掉了 C++ 回调扩展）：交回 Python 走完整流程。
    LOG(LOG_SCRIPTING, "[Callback] Triggering Python 'start_game' event");
    PythonEventEngine engine;
    engine.trigger("start_game", 0);
    LOG(LOG_INFO, "[Callback] Game started successfully!");
}
void CallbackManager::onPyRpc(ConnectInstance* m_session, const std::vector<uint8_t>& packet)
{
    // 逐包日志已移除：PyRpc 含心跳/鉴权等高频包，每条都打会刷屏。
    PyRpc rpc;
    rpc.Deserializ(packet);
    // Intercept AI command responses (ExecuteCommandOutputEvent / AfterExecuteCommandEvent)
    // and queue them by uuid for sendaicmd_with_resp.
    try_parse_ai_response((const uint8_t*)rpc.rpcdata.data(), rpc.rpcdata.size());
    // OnPlayerDie / 重生：原生解析并落表（原 前置_玩家死亡检测 的 C++ 下沉）。
    // 命中后直接更新玩家表 + 实体表 alive 位，并触发 on_player_die / on_player_respawn。
    {
        PlayerDieEvent dieEv;
        if (try_parse_player_die((const uint8_t*)rpc.rpcdata.data(),
                                 rpc.rpcdata.size(), dieEv)) {
            char* name = NeoApplyPlayerDie(dieEv.pid, dieEv.died ? 1 : 0);
            if (name && *name) {
                neolib_notify_player_die(name, dieEv.pid, dieEv.died ? 1 : 0);
            }
            free(name);   // NeoApplyPlayerDie 返回 malloc 副本；nullptr 时 free 安全
        }
    }
    // 框架级 RPC 命令（S2CHeartBeat / GetStartType / GetMCPCheckNum / c）已由 C++ 就地处理，
    // 不再需要 Python 往返；只有未识别的命令才继续派发 on_rpc 给插件。
    if (McpRpc::HandlePayload(rpc.rpcdata, m_session)) return;
    PythonEventEngine engine;
    // 逐包日志会随聊天/玩家等高频 ModEventS2C（典型 46 字节）刷屏，
    // 降为 VERBOSE：默认日志级别下不输出，排查时再临时打开。
    LOG(LOG_VERBOSE, "[Callback] Triggering Python 'on_rpc' event, data size: ", rpc.rpcdata.size());
    engine.triggerBytesAsync("on_rpc", rpc.rpcdata);
}

void CallbackManager::onDisconnect(ConnectInstance* m_session, const std::vector<uint8_t>& packet)
{
    LOG(LOG_WARN, "[Callback] onDisconnect - Received disconnect packet, size: ", packet.size());
    Logger::getInstance().log(LOG_NETWORK, "Engine disconnect.");
    Disconnect d;
    d.Deserializ(packet);
    // reason 是协议里的 DisconnectFailReason 枚举，比 message 更有诊断价值：
    // 服务端踢人时 message 通常为空（如 bad_packet），枚举名才是真正的原因。
    LOG(LOG_ERROR, "[Callback] Disconnect reason: ", d.reason, " (", Disconnect::reasonName(d.reason), ")",
        ", message: ", d.message);
    {
        std::string line = "disconnect: " + Disconnect::reasonName(d.reason);
        // 控制台代码页在启动时已切 CP_UTF8（application.cpp 的 SetConsoleOutputCP），
        // 直接输出 UTF-8 原文即可；此前包一层 utf8ToGbk 会得到双重编码的乱码字节。
        if (!d.message.empty()) line += " - " + d.message;
        cout << line << '\n';
        // 断线原因同步落进 text_wire.log：一次运行的文件里就能同时看到
        // 「入站布局 / 出站原文 / 为什么被踢」三段，不必来回翻控制台。
        TextWireTrace(line);
        // 入站包记录（server_packets.log）里追加尾注：reason 是枚举值+名字，
        // message 是服务端给的文本（如「因违规游戏行为…」），两者一起落盘。
        ServerPacketTrace::MarkDisconnect(d.reason, Disconnect::reasonName(d.reason), d.message);
    }
    m_session->markDisconnected();
    // A4：把断线原因交给 Text 布局层 —— 若刚发过出站 Text 就被 bad_packet(90) 踢了，
    // 下一次发送自动换成另一套布局（失败后重试一次），不必等重启。
    TextNotifyDisconnectReason((unsigned char)d.reason);
    PythonEventEngine engine;
    engine.trigger("on_disconnect", d.message);
    // 插件方必须停：不能只靠"插件自己注册了 on_disconnect"。
    // （完整说明见 _comment_backup 同名文件）
    PluginManager::NotifyAndForceStopPlugins(
        std::string("disconnect(") + Disconnect::reasonName(d.reason) + ")");
    // 缓存的是「本会话服务端状态」，断开后即失效：不清就让方块实体 NBT / 容器内容
    // 随会话无限累积（四个表都只增不删），且同坐标会跨会话/跨服务器命中旧数据。
    // 必须在 trigger 之后清 —— 插件在 on_disconnect 里可能还要读最后一份状态。
    BlockDataStore::Clear();
    EntityStateStore::Clear();   // 同上：玩家列表/世界快照也是「本会话状态」，跨会话必须清
    // M47：断线后不会再有 133 回包 ⇒ 在飞的结构请求必须摘表，否则名字永久占位、
    // 重连后首次同名请求会撞上 "duplicate structure name already in flight"。
    //（等待者本身由各自超时退出，不会永久挂住。）
    StructureRequestManager::ClearPending();
    if (Params::disout) {
        LOG(LOG_WARN, "[Callback] disout flag set, requesting application exit");
        // S30：本函数常在**收包线程 / 事件线程**上执行 —— 直接 exit(0) 会与仍持
        // peer 锁、GIL 的其它线程并发跑 atexit 链（退出卡死/崩溃）。改为置退出请求，
        // 由主线程 WaitForever() 在安全点统一退出。
        Params::RequestExit(0);
    }
}

void CallbackManager::onText(ConnectInstance* m_session, const std::vector<uint8_t>& packet)
{
    //cout << Easy::StringToHex(string((char*)packet.data(), packet.size())) << endl;
    // 文本包是聊天/提示的主通道，一条进服播报就能触发好几条。逐包两条日志
    // （收到 + 类型）在正常使用中就是纯噪音，降到 VERBOSE：排查时临时开日志级别即可。
    LOG(LOG_VERBOSE, "[Callback] onText - Received text packet, size: ", packet.size());
    PythonEventEngine engine;
    Text rpc;
    rpc.Deserializ(packet);
    LOG(LOG_VERBOSE, "[Callback] Text message type: ", (int)rpc.type);

    // chat(1) 与 whisper(7) 都要进 NeoLib：
    if ((rpc.type == 1 || rpc.type == 7) && !rpc._data.empty()) {
        NeoPushChatTyped(rpc._data.c_str(), rpc._data2.c_str(), rpc.type);
        if (rpc.type == 1) {
            neolib_notify_chat_message(rpc._data.c_str(), rpc._data2.c_str());
        }
    }

    LOG(LOG_VERBOSE, "[Callback] Triggering Python 'on_text' event");
    // 命令方块中继的回显窗口：命令方块执行 /fill、/say 之类会回非聊天类 Text，
    // 中继按时间窗把这段时间里的回显当作这条命令的近似输出。
    // 聊天(1)/私聊(7) 与 advMode.*（命令方块界面自带的提示串）都不算命令输出。
    if (rpc.type != 1 && rpc.type != 7) {
        std::string line = rpc.message;
        if (!line.empty() && line.find("advMode.") == std::string::npos) {
            if (line.compare(0, 1, "{") == 0) {
                Json::Value root;
                Json::Reader reader;
                if (reader.parse(line, root) && root.isObject() && root["rawtext"].isArray()) {
                    std::string joined;
                    for (const Json::Value& seg : root["rawtext"]) {
                        if (!seg.isObject()) continue;
                        if (seg["text"].isString()) joined += seg["text"].asString();
                        else if (seg["translate"].isString()) joined += seg["translate"].asString();
                    }
                    if (!joined.empty()) line = joined;
                }
            }
            CmdRelayText::Push(line);
        }
    }
    // proton.py 契约：4 参 (source, message, type, params)，位置不能错。
    engine.triggerAsync("on_text", rpc.source_name, rpc.message, (int)rpc.type, rpc.parameters);

    // 兼容层：结构化 OnTextPacket（on_text 已在上方直接触发）。
    TriggerTextCompatEvents(rpc);
}
void CallbackManager::onAddPlayer(ConnectInstance* m_session, const std::vector<uint8_t>& packet)
{
    LOG(LOG_ENTITY, "[Callback] onAddPlayer - Received add player packet, size: ", packet.size());
    AddPlayer ap;
    ap.Deserializ(packet);

    // 原生状态：实体表 + 玩家表（name/uuid/平台聊天 ID/位置/朝向）
    const int64_t euid = (int64_t)ap.EntityRuntimeID;   // 玩家实体的 unique id 与 runtime id 一致
    NeoUpsertEntity(euid, (int64_t)ap.EntityRuntimeID, "minecraft:player",
                    ap.Position.x, ap.Position.y, ap.Position.z, ap.Yaw, ap.Pitch);
    if (!ap.uuid.empty()) {
        // ⚠ ap.uuid 是**16 字节原始 UUID**（AddPlayer.cpp:22 用 assign(ptr, 16) 读出），
        char uuid36[37] = {0};
        NeoUuid36FromBytes(reinterpret_cast<const uint8_t*>(ap.uuid.data()), uuid36);
        NeoUpsertPlayer(ap.userName.c_str(), uuid36, nullptr,
                        ap.PlatformChatID.c_str(), nullptr,
                        euid, ap.BuildPlatform, 0, 0, 0);
        // 设备 ID 也归档：PlayerDeviceID(uuid) 此前恒为空（本函数从来没调过 setter）。
        if (!ap.DeviceID.empty()) {
            NeoSetPlayerDeviceID(uuid36, ap.DeviceID.c_str());
        }
    }
    neolib_notify_entity_spawn(euid, (int64_t)ap.EntityRuntimeID, "minecraft:player");

    if (Params::extra_callbacks) {
        PythonEventEngine engine;
        engine.triggerAsync("on_add_player_parsed", (int)0, (uint64_t)0);
    }
}
void CallbackManager::onPlayerList(ConnectInstance* m_session, const std::vector<uint8_t>& packet)
{
    LOG(LOG_ENTITY, "[Callback] onPlayerList - Received player list packet, size: ", packet.size());
    PlayerList pl;
    pl.Deserializ(packet);
    // 原生状态：填充 EntityStateStore 的玩家列表（Python `game_state.get_players()` 的数据源）。
    // 此前 StorePlayers 零调用点 ⇒ get_players() 恒返回空表。与下方 NeoLib 玩家表并行维护：
    // 两者用途不同（本表按 PlayerList 协议字段原样回读，NeoLib 表供 uuid/xuid 反查）。
    EntityStateStore::StorePlayers(pl);

    // 原生状态：填充 NeoLib 玩家表（真实 UUID / XUID / EntityUniqueID）。
    // 不可用「列表下标 + 1」之类的伪造值，否则 GetEntityUniqueID 一类反查恒对不上。
    std::vector<std::string> names;
    std::vector<std::string> uuids;
    std::vector<std::string> xuids;
    std::vector<int64_t>     euids;
    std::vector<int64_t>     rids;

    names.reserve(pl.Entries.size());
    uuids.reserve(pl.Entries.size());
    xuids.reserve(pl.Entries.size());
    euids.reserve(pl.Entries.size());
    rids.reserve(pl.Entries.size());

    // 本地玩家的 unique id 用于识别「自己的条目」：服务端下发的名字才是权威值
    // （启动器的 DisplayName 只是进服前的占位，可能被服务端改名）。
    const int64_t localEuid = NeoGetLocalPlayerUniqueId();

    for (const auto& entry : pl.Entries) {
        char u36[40] = { 0 };
        NeoUuid36FromBytes(entry.UUID.data(), u36);

        if (pl.IsRemoveAction()) {
            NeoRemovePlayer(u36);
            neolib_notify_player_leave(u36);
            continue;
        }

        NeoUpsertPlayer(entry.Username.c_str(), u36,
                        entry.XUID.empty() ? nullptr : entry.XUID.c_str(),
                        entry.PlatformChatID.empty() ? nullptr : entry.PlatformChatID.c_str(),
                        entry.Skin.SkinID.empty() ? nullptr : entry.Skin.SkinID.c_str(),
                        entry.EntityUniqueID, entry.BuildPlatform,
                        0, entry.Host ? 1 : 0, entry.SubClient ? 1 : 0);

        // 自己的条目：以服务端名字为准（bot_name / get_robotname 的数据源）
        if (localEuid != 0 && entry.EntityUniqueID == localEuid)
            NeoSetLocalPlayerName(entry.Username.c_str());

        names.push_back(entry.Username);
        uuids.push_back(u36);
        xuids.push_back(entry.XUID);
        euids.push_back(entry.EntityUniqueID);

        // runtime_id 来自实体表（AddPlayer 建立），拿不到则为 0
        rids.push_back(0);
    }

    // 继续保留旧的 simple 通道（Python 侧 neolib.player_list_simple 事件）
    if (!names.empty()) {
        const int32_t count = (int32_t)names.size();
        std::vector<const char*> name_cstrs;
        name_cstrs.reserve(names.size());
        for (size_t i = 0; i < names.size(); i++) name_cstrs.push_back(names[i].c_str());
        std::vector<const char*> uuid_cstrs;
        uuid_cstrs.reserve(uuids.size());
        for (size_t i = 0; i < uuids.size(); i++) uuid_cstrs.push_back(uuids[i].c_str());
        std::vector<const char*> xuid_cstrs;
        xuid_cstrs.reserve(xuids.size());
        for (size_t i = 0; i < xuids.size(); i++) xuid_cstrs.push_back(xuids[i].c_str());
        neolib_update_player_list(count,
                                  name_cstrs.data(), rids.data(),
                                  uuid_cstrs.data(), xuid_cstrs.data(), euids.data());
    }

    PythonEventEngine engine;
    engine.triggerAsync("on_player_list", pl);

}
void CallbackManager::onDeathInfo(ConnectInstance* m_session, const std::vector<uint8_t>& packet) {
    LOG(LOG_ENTITY, "[Callback] onDeathInfo - Received death info packet, size: ", packet.size());
    if (Params::extra_callbacks) {
        PythonEventEngine engine;
        engine.triggerAsync("on_death_info_parsed", (int)0, (uint64_t)0);
    }
}
void CallbackManager::onIDCommandOutput(ConnectInstance* m_session, const std::vector<uint8_t>& packet) {
    // 逐包日志已移除：CommandOutput 随命令洪流可达数百条/秒，静默处理即可。
    CommandOutput co;
    co.Deserializ(packet);

    // 原生状态：写入命令响应队列 + 拉式事件队列（prism.sendcmd_with_resp 与
    {
        auto j_escape = [](const std::string& s) -> std::string {
            std::string o;
            o.reserve(s.size() + 8);
            o.push_back('"');
            for (char c : s) {
                switch (c) {
                case '"':  o += "\\\""; break;
                case '\\': o += "\\\\"; break;
                case '\n': o += "\\n";  break;
                case '\r': o += "\\r";  break;
                case '\t': o += "\\t";  break;
                default:
                    if (static_cast<unsigned char>(c) < 0x20) o += "\\u0000";
                    else o.push_back(c);
                }
            }
            o.push_back('"');
            return o;
        };

        char uuid36[37] = {0};
        NeoUuid36FromBytes(co.Origin.UUID.data(), uuid36);

        std::string j = "{\"CommandOrigin\":{\"Origin\":";
        j += std::to_string(co.Origin.Origin);
        j += ",\"UUID\":\"" + std::string(uuid36) + "\"";
        j += ",\"RequestID\":" + j_escape(co.Origin.RequestID);
        j += ",\"PlayerUniqueID\":" + std::to_string(co.Origin.PlayerUniqueID);
        j += "},\"OutputType\":" + std::to_string(co.OutputType);
        j += ",\"SuccessCount\":" + std::to_string(co.SuccessCount);
        j += ",\"OutputMessages\":[";
        for (size_t i = 0; i < co.OutputMessages.size(); ++i) {
            if (i) j += ",";
            j += "{\"Success\":";
            j += (co.OutputMessages[i].Success ? "true" : "false");
            j += ",\"Message\":" + j_escape(co.OutputMessages[i].Message);
            j += ",\"Parameters\":[";
            for (size_t k = 0; k < co.OutputMessages[i].Parameters.size(); ++k) {
                if (k) j += ",";
                j += j_escape(co.OutputMessages[i].Parameters[k]);
            }
            j += "]}";
        }
        j += "],\"DataSet\":" + j_escape(co.DataSet) + "}";

        // retrieverID = 命令的 RandomUUID。★ 取 Origin.UUID，不是 Origin.RequestID ★
        NeoPushCommandOutput(uuid36, co.SuccessCount, j.c_str());
    }

    // 注意：这里**不要**再顺手拷贝一份 OutputMessages 的 Message —— 曾经的
    // `std::vector<std::string> strings` 只是把每条消息深拷一遍然后丢弃（零使用），
    // 而 79 号包在 `/list` 轮询、指令流水线场景下是高频的，属于纯白付的分配+拷贝。
    PythonEventEngine engine;
    engine.triggerAsync("on_command_output", co);
}

void CallbackManager::onIDMovePlayer(ConnectInstance* m_session, const std::vector<uint8_t>& data)
{
    MovePlayer mp;
    mp.Deserializ(data);
    // 每帧移动包：先判空再解引用（断线瞬间可能为 nullptr）
    LocalPlayer* localPlayer = get_local_player_or_null(m_session);
    if (!localPlayer) return;
    int64_t localId = localPlayer->GetEntityRuntimeIDDirect();

    if (mp.EntityRuntimeID == localId)
    {
        Vec3 oldPos = localPlayer->GetPositionDirect();
        float dx = mp.Position.x - oldPos.x;
        float dy = mp.Position.y - oldPos.y;
        float dz = mp.Position.z - oldPos.z;
        float dist2 = dx * dx + dy * dy + dz * dz;

        // 服务端发起的传送判据取**并集**（两者都保留）：
        const bool isModeTeleport = (mp.Mode == MoveModeTeleport);
        bool isTP = isModeTeleport || (dist2 > 100.0f);

        localPlayer->SetPositionDirect(mp.Position);
        // 它的 on_ground 就是服务端对该 tick「我方在不在空中」的权威回答 —— 服务端自己
        // 模拟下落时每 tick 都会带一条，所以这是两条落地状态来源里更频繁的一条。
        // Params::pos_gravity 打开时它会被回填进出站 PlayerAuthInput.isOnGround。
        localPlayer->SetOnGroundDirect(mp.OnGround);
        // 于是 neolib.get_player_on_ground() / get_bot_extend_info().BotOnGround 恒返回 0。
        // ⚠ 本轮改为**合并写入**（NeoSetLocalPlayerOnMove）：原实现是 4 个 setter 各自
        //   加锁，而 MovePlayer 每 tick 一条 ⇒ 单包 4 次串行加锁。字段条件逐字等价。
        NeoSetLocalPlayerOnMove(mp.OnGround ? 1 : 0,
                                localId, 0,
                                mp.Position.x, mp.Position.y, mp.Position.z, -1,
                                mp.Yaw, mp.Pitch, mp.HeadYaw);
        if (isTP)
        {
            LOG(LOG_VERBOSE, "[Callback] onIDMovePlayer TP detected! mode:", (int)mp.Mode,
                " dist:", sqrtf(dist2), ",",
                "from:", oldPos.x, ",", oldPos.y, ",", oldPos.z, ",",
                "to:", mp.Position.x, ",", mp.Position.y, ",", mp.Position.z);
            localPlayer->SetReadyPosDeltaDirtyDirect(true);
            // 本机传送落地打一条 INFO：导入链里每次「tp @s 到方块旁」之后都在轮询落点，
            // 之前拿不到任何能对齐的时刻，只能靠猜「1.8s 是不是 tp 慢」。这条带上一跳
            // 的间隔，下次日志里直接能对上旁边那行 ⏱ 段耗时。
            static long long s_lastTpMs = 0;
            const long long nowMs = static_cast<long long>(timeutil::NowMs());
            LOG(LOG_INFO, "[tp] 本机传送落地 pos=(", mp.Position.x, ",",
                mp.Position.y - kPlayerEyeHeight, ",",
                mp.Position.z, ") 距上一次传送 ", (s_lastTpMs ? nowMs - s_lastTpMs : 0), "ms");
            s_lastTpMs = nowMs;
        }

        // ★ 传送回执照 FFM 的口径**当场发**（带上刚 addInput 的 bit 37）：
        // ⚠ 默认配置下**没有**周期性 PlayerAuthInput（见 onIDRespawn state=1 处的说明），
        if (isModeTeleport && Params::pos_sync)
        {
            ClientInstance* ci = m_session ? m_session->getClientInstance() : nullptr;
            if (ci) {
                // 先置位再回推：传送后的第一条 auth input 必须带这一位，服务端才认
                localPlayer->addInput(HANDLED_TELEPORT);
                ci->updateLocalPlayerStateOnServer();
                LOG(LOG_VERBOSE, "[Callback] Server teleport (MovePlayer mode=teleport) acked: "
                    "PlayerAuthInput{position=", mp.Position.x, ",", mp.Position.y, ",", mp.Position.z,
                    ", InputFlagHandledTeleport} pushed");
            } else {
                // 没有 ClientInstance 可回推：绝不把标志留在 inputData 里（宁可不回执，
                // 也不能让它污染后续任何一条 auth input）。
                localPlayer->removeInput(HANDLED_TELEPORT);
            }
        }

        static Vec3 lastLocalPos = {0, 0, 0};
        static bool hasLastLocalPos = false;
        float ldx = mp.Position.x - lastLocalPos.x;
        float ldy = mp.Position.y - lastLocalPos.y;
        float ldz = mp.Position.z - lastLocalPos.z;
        float ldist2 = ldx * ldx + ldy * ldy + ldz * ldz;
        if (!hasLastLocalPos || ldist2 > 0.0025f || isTP)
        {
            lastLocalPos = mp.Position;
            hasLastLocalPos = true;
            LOG(LOG_VERBOSE, "[Callback] onIDMovePlayer localPlayer pos:",
                mp.Position.x, ",", mp.Position.y, ",", mp.Position.z);
            PythonEventEngine engine;
            engine.triggerAsync("on_local_move_player", mp.Position.x,
                                mp.Position.y - kPlayerEyeHeight, mp.Position.z);
        }
    }
    else
    {
        // 有界缓存（原先的 static unordered_map 只写不擦，无界增长）
        static BoundedPosCache<Vec3> lastPositions;

        Vec3 prev{};
        bool shouldTrigger = false;
        if (!lastPositions.find(mp.EntityRuntimeID, prev))
        {
            shouldTrigger = true;
        }
        else
        {
            float dx = mp.Position.x - prev.x;
            float dy = mp.Position.y - prev.y;
            float dz = mp.Position.z - prev.z;
            float dist2 = dx * dx + dy * dy + dz * dz;
            if (dist2 > 0.0025f)
            {
                shouldTrigger = true;
            }
        }
        lastPositions.set(mp.EntityRuntimeID, mp.Position);

        // 原生状态：其它实体位置（neolib.get_entity_pos 的数据源）。
        // MovePlayer 只给 runtime_id，需经 AddPlayer 建立的 runtime_id -> unique_id 映射。
        NeoSetEntityPosByRuntimeId(mp.EntityRuntimeID,
                                   mp.Position.x, mp.Position.y, mp.Position.z,
                                   mp.Yaw, mp.Pitch);

        if (shouldTrigger)
        {
            LOG(LOG_VERBOSE, "[Callback] onIDMovePlayer entityId:", mp.EntityRuntimeID, ",",
                "pos:", mp.Position.x, ",", mp.Position.y, ",", mp.Position.z);
            PythonEventEngine engine;
            engine.triggerAsync("on_move_player", mp.Position.x,
                                mp.Position.y - kPlayerEyeHeight, mp.Position.z);
        }
    }
}
void CallbackManager::onIDMoveActorAbsolute(ConnectInstance* m_session, const std::vector<uint8_t>& data)
{
    // 借用构造：只读解析，省掉 BinaryReader 拥有语义构造函数的一整份包体拷贝
    BinaryReader br(data.data(), data.size(), BinaryReader::borrow);
    // move_actor_absolute.go：Varuint64(EntityRuntimeID) Uint8(Flags) Vec3(Position) ByteFloat×3(Rotation)。
    // flags 线上只有 1 字节（不是 varint），按 varint 读会在第 7 位置位时多吃一字节，
    // 紧随其后的 Position 整体错位。
    int64_t entityId = static_cast<int64_t>(br.ReadVarUInt64());
    br.ReadUInt8();                       // Flags（本函数不使用）
    Vec3 pos = br.ReadVec3();

    // 每帧实体移动包：判空后再解引用
    LocalPlayer* localPlayer = get_local_player_or_null(m_session);
    if (!localPlayer) return;

    if (entityId != localPlayer->GetEntityRuntimeIDDirect())
    {
        // 有界缓存（原先的 static unordered_map 只写不擦，无界增长）
        static BoundedPosCache<Vec3> lastPositions;

        Vec3 prev{};
        bool shouldTrigger = false;
        // 单次加锁完成「读旧值 → 判位移 → 写新值」（原 find() + set() 两次取锁）
        lastPositions.update(entityId, [&](Vec3& cached, bool existed) {
            prev = cached;
            if (!existed)
            {
                shouldTrigger = true;
            }
            else
            {
                float ddx = pos.x - prev.x;
                float ddy = pos.y - prev.y;
                float ddz = pos.z - prev.z;
                float dist2 = ddx * ddx + ddy * ddy + ddz * ddz;
                if (dist2 > 0.0025f)
                {
                    shouldTrigger = true;
                }
            }
            cached = pos;
        });

        if (shouldTrigger)
        {
            LOG(LOG_VERBOSE, "[Callback] MoveActorAbsolute entityId:", entityId, ",",
                "pos:", pos.x, ",", pos.y, ",", pos.z);
            PythonEventEngine engine;
            engine.triggerAsync("on_move_absolute", pos.x, pos.y, pos.z);
        }
    }
}
void CallbackManager::onIDMoveActorDelta(ConnectInstance* m_session, const std::vector<uint8_t>& data)
{
    static constexpr uint16_t FLAG_HAS_X = 1 << 0;
    static constexpr uint16_t FLAG_HAS_Y = 1 << 1;
    static constexpr uint16_t FLAG_HAS_Z = 1 << 2;
    static constexpr uint16_t FLAG_HAS_ROT_X = 1 << 3;
    static constexpr uint16_t FLAG_HAS_ROT_Y = 1 << 4;
    static constexpr uint16_t FLAG_HAS_ROT_Z = 1 << 5;
    static constexpr uint16_t FLAG_ON_GROUND = 1 << 6;
    static constexpr uint16_t FLAG_TELEPORT = 1 << 7;
    static constexpr uint16_t FLAG_FORCE_MOVE = 1 << 8;

    try
    {
        // 借用构造：只读解析，省掉一整份包体的分配 + 拷贝
        BinaryReader br(data.data(), data.size(), BinaryReader::borrow);
        // move_actor_delta.go：Varuint64(EntityRuntimeID) Uint16(Flags) 然后按标志位
        // 逐个可选字段（f32 位移 / u8 旋转）。**没有**尾随的 on_ground / teleport /
        // force_move 布尔 —— 原实现在结尾多读了 3 个 bool，全部落在包尾之外。
        int64_t entityId = static_cast<int64_t>(br.ReadVarUInt64());
        uint16_t flags = br.ReadUInt16();

        float dx = 0.0f, dy = 0.0f, dz = 0.0f;

        if (flags & FLAG_HAS_X) dx = br.ReadFloat();
        if (flags & FLAG_HAS_Y) dy = br.ReadFloat();
        if (flags & FLAG_HAS_Z) dz = br.ReadFloat();

        if (flags & FLAG_HAS_ROT_X)
        {
            br.ReadUInt8();
        }
        if (flags & FLAG_HAS_ROT_Y)
        {
            br.ReadUInt8();
        }
        if (flags & FLAG_HAS_ROT_Z)
        {
            br.ReadUInt8();
        }

        // 这三个状态位都在 flags 里，不是包尾的独立字段
        const bool isOnGround = (flags & FLAG_ON_GROUND) != 0;
        const bool isTeleport = (flags & FLAG_TELEPORT) != 0;
        const bool isForceMove = (flags & FLAG_FORCE_MOVE) != 0;
        (void)isOnGround;
        (void)isForceMove;

        // 每帧实体移动包：判空后再解引用
        LocalPlayer* localPlayer = get_local_player_or_null(m_session);
        if (!localPlayer) return;

        if (entityId != localPlayer->GetEntityRuntimeIDDirect())
        {
            // 累积位置：MoveActorDelta 是增量包，只带本次变化的轴。
            // 语义是「读出现值 → 按 flag 覆盖单轴 → 写回」，不能用
            // 一次 set 覆盖整个 Vec3，否则未置位的轴会被清零。
            static BoundedPosCache<Vec3> accumPositions;
            Vec3 currentPos;
            // 单次加锁完成「取旧值 → 按 flag 覆盖单轴 → 写回」（原 find() + set() 两次取锁）
            accumPositions.update(entityId, [&](Vec3& cached, bool existed) {
                if (!existed)
                {
                    // 首次见到该实体：三轴都取包内值作为初值
                    cached.x = dx;
                    cached.y = dy;
                    cached.z = dz;
                }
                else
                {
                    if (flags & FLAG_HAS_X) cached.x = dx;
                    if (flags & FLAG_HAS_Y) cached.y = dy;
                    if (flags & FLAG_HAS_Z) cached.z = dz;
                }
                currentPos = cached;
            });

            static BoundedPosCache<Vec3> lastTriggerPositions;
            Vec3 lastTrigger{};
            bool shouldTrigger = false;
            lastTriggerPositions.update(entityId, [&](Vec3& cached, bool existed) {
                lastTrigger = cached;
                if (!existed)
                {
                    shouldTrigger = true;
                }
                else
                {
                    float ddx = currentPos.x - lastTrigger.x;
                    float ddy = currentPos.y - lastTrigger.y;
                    float ddz = currentPos.z - lastTrigger.z;
                    float dist2 = ddx * ddx + ddy * ddy + ddz * ddz;
                    if (dist2 > 0.0025f)
                    {
                        shouldTrigger = true;
                    }
                }
                cached = currentPos;
            });

            if (shouldTrigger)
            {
                LOG(LOG_VERBOSE, "[Callback] MoveActorDelta entityId:", entityId, ",",
                    "absPos:", currentPos.x, ",", currentPos.y, ",", currentPos.z, ",",
                    "flags:", flags, ",", "tele:", (int)isTeleport);
                PythonEventEngine engine;
                engine.triggerAsync("on_move_delta", currentPos.x, currentPos.y, currentPos.z);
            }
        }
    }
    catch (const std::exception& e)
    {
        LOG(LOG_WARN, "[Callback] MoveActorDelta parse failed size:", data.size(),
            " err:", e.what());
    }
}
void CallbackManager::onIDCorrectPlayerMovePrediction(ConnectInstance* ctx, const std::vector<uint8_t>& data)
{
    // CorrectPlayerMovePrediction：prediction_type(u8) position(vec3f) delta(vec3f)
    // rotation(vec2f) angular_velocity(option) on_ground(bool) tick(varint64)。
    // 借用构造：本函数只读解析，不要用拥有语义构造（会 new[] + memcpy 整包）。
    BinaryReader br(data.data(), data.size(), BinaryReader::borrow);
    unsigned char predictionType = br.ReadUInt8();   // 0=player, 1=vehicle
    Vec3 pos = br.ReadVec3();
    br.ReadVec3();                                    // delta, ignored
    // correct_player_move_prediction.go：Uint8(PredictionType) Vec3(Position) Vec3(Delta)
    // if PredictionType == Vehicle { Vec2(Rotation) + option(angular_velocity) }
    // Bool(OnGround) Varuint64(Tick)。rotation 只在 vehicle 类型存在，无条件读会错位。
    if (predictionType == 1) {                        // vehicle
        br.ReadVec2();                                // rotation, ignored
        if (br.ReadUInt8() != 0) {                    // optional angular velocity
            br.ReadFloat();                           // ignored
        }
    }
    bool onGround = true;
    // 服务端纠正我方预测位置时必然附上「那个 tick 你到底在不在空中」，丢掉它等于把
    // 唯一的权威落地信息扔掉 ⇒ 出站 on_ground 只能继续恒写 true ⇒ 服务端永远不给
    // 机器人施加重力。Params::pos_gravity 打开后，这里就是"让机器人受重力"的关键输入。
    br.ReadBool(onGround);
    br.ReadVarUInt64();                               // tick, ignored

    if (predictionType == 0) {
        // 判空：断线时 getLocalPlayer() 可能为 nullptr
        LocalPlayer* localPlayer = get_local_player_or_null(ctx);
        if (localPlayer) {
            const Vec3 beforePos = localPlayer->GetPositionDirect();
            localPlayer->SetPositionDirect(pos);
            localPlayer->SetOnGroundDirect(onGround);
            NeoSetLocalPlayerOnGround(onGround ? 1 : 0);
            // 两套状态存储同步：本包是服务端对**本地玩家**位置的权威校正，
            // 只写 LocalPlayer 会让 neolib.get_player_pos / prism.get_pos_xyz 继续
            // 报出服务端刚刚否掉的那个预测坐标。-1 = 本包不带维度，保持不变。
            NeoSetLocalPlayerPos(pos.x, pos.y, pos.z, -1);

            // 大位移校正 = 服务端实质上把机器人搬走了，等价于一次传送：
            // 下一帧 auth input 必须带 InputFlagHandledTeleport，服务端才认我方新位置。
            const float ddx = pos.x - beforePos.x;
            const float ddy = pos.y - beforePos.y;
            const float ddz = pos.z - beforePos.z;
            if (ddx * ddx + ddy * ddy + ddz * ddz > 0.25f) {
                localPlayer->addInput(HANDLED_TELEPORT);
            }
        }
    }
    // 刷屏控制：本地预测与服务端权威位置不一致时，服务端会**每 tick**重发本包
    static std::mutex s_predLogMutex;
    static std::chrono::steady_clock::time_point s_predLastLog{};
    static unsigned s_predSuppressed = 0;

    bool emitLog = false;
    unsigned dropped = 0;
    {
        std::lock_guard<std::mutex> lock(s_predLogMutex);
        const auto now = std::chrono::steady_clock::now();
        if (s_predLastLog.time_since_epoch().count() == 0 ||
            now - s_predLastLog >= std::chrono::seconds(5)) {
            emitLog = true;
            dropped = s_predSuppressed;
            s_predSuppressed = 0;
            s_predLastLog = now;
        } else {
            ++s_predSuppressed;
        }
    }
    if (emitLog) {
        if (dropped > 0) {
            LOG(LOG_ENTITY, "[Callback] onIDCorrectPlayerMovePrediction - corrected position: ",
                pos.x, ", ", pos.y, ", ", pos.z, " (", dropped, " suppressed)");
        } else {
            LOG(LOG_ENTITY, "[Callback] onIDCorrectPlayerMovePrediction - corrected position: ",
                pos.x, ", ", pos.y, ", ", pos.z);
        }
    }
}
// Respawn(11) —— 死亡 → 重生序列（客户端 -> 服务端方向）
// ⚠⚠ 服务端在重生流程里会连发**两个** Respawn，两个的 State 不同。
void CallbackManager::onIDRespawn(ConnectInstance* ctx, const std::vector<uint8_t>& s)
{
    Respawn rs;
    rs.Deserializ(s);
    // 判空：断线时 getClientInstance() 可能为 nullptr
    ClientInstance* ci = ctx ? ctx->getClientInstance() : nullptr;
    LocalPlayer* lp = get_local_player_or_null(ctx);

    switch (rs.State) {
    case RespawnStateSearchingForSpawn:
        // respawn() = Respawn{state=2, pos=(0,0,0)} + PlayerAction{action=7, face=-1}
        if (ci) {
            ci->respawn();
            LOG(LOG_SERVER, "[Callback] Respawn(state=0 SearchingForSpawn) -> replied Respawn{2} + PlayerAction{7}");
        } else {
            LOG(LOG_WARN, "[Callback] Respawn(state=0 SearchingForSpawn) -> no client instance, cannot reply");
        }
        break;
    case RespawnStateReadyToSpawn:
        // FFM 在这一支连发 5 个 PlayerAuthInput（间隔 150ms）把重生坐标顶给服务端。
        // ⚠⚠ 但**必须在这里主动触发一次推送**，不能只指望 tick 线程：
        if (lp) {
            lp->SetPosition(rs.Position, true);
            lp->SetReadyPosDeltaDirtyDirect(true);   // S48：加锁写（原来裸写字段）
            // 这个值和改造前出站 on_ground 恒写的 true 相同 ⇒ 零行为差异；
            // 之后继续由 MovePlayer / CorrectPlayerMovePrediction 修正。
            lp->SetOnGroundDirect(true);             // S48：加锁写
            NeoSetLocalPlayerOnGround(1);
            // 两套状态存储必须同时更新：本函数改造前是**唯一**不写 NeoSetLocalPlayerPos 的
            NeoSetLocalPlayerPos(rs.Position.x, rs.Position.y, rs.Position.z, -1);
            //   **两处之一**（另一处是 onIDMovePlayer 的 teleport 回执）。关掉即退回改造前
            //   「只写本地状态、不推送」的缺陷行为 —— 仅供排查用，插件用 tools.pos_sync(False) 热切换。
            if (ci && Params::pos_sync) {
                ci->updateLocalPlayerStateOnServer();
            }
        }
        LOG(LOG_SERVER, "[Callback] Respawn(state=1 ReadyToSpawn) pos=", rs.Position.x, ",",
            rs.Position.y, ",", rs.Position.z,
            lp ? (Params::pos_sync
                      ? " -> position adopted + PlayerAuthInput pushed to server"
                      : " -> position adopted, push DISABLED (pos_sync=false)")
               : " -> local player not ready, ignored");
        break;
    case RespawnStateClientReadyToSpawn:
    default:
        // 服务端不会下发 state=2（那是客户端的回执值）；真收到也不该再回，否则成环。
        LOG(LOG_SERVER, "[Callback] Respawn(state=", (int)rs.State, ") -> no reply by design");
        break;
    }

    PythonEventEngine engine;
    engine.triggerAsync("on_respawn", rs.State, rs.EntityRuntimeID);
}
void CallbackManager::onContainerOpen(ConnectInstance* m_session, const std::vector<uint8_t>& packet) {
    ContainerOpen pkt;
    pkt.Deserializ(packet);
    BlockDataStore::StoreContainerOpen(pkt.ToInfo());
    // 提到 INFO：容器是否真的打开是「开箱」这条链路的关键判据，VERBOSE 级别下日志里看不到。
    LOG(LOG_VERBOSE, "[Callback] onContainerOpen - window: ", (int)pkt.WindowID, " type: ", (int)pkt.WindowType, " pos: ", pkt.Position.x, ",", pkt.Position.y, ",", pkt.Position.z);
}

// ContainerClose(47) server -> client：服务端强制关闭窗口（容器方块被破坏、玩家走远等）。
// 必须同步清理本地缓存：否则该坐标上的旧开窗信息会一直命中 GetContainerAt，
void CallbackManager::onContainerClose(ConnectInstance* m_session, const std::vector<uint8_t>& packet) {
    if (packet.empty()) return;
    ContainerClose pkt;
    pkt.Deserializ(packet);
    BlockDataStore::RemoveWindow(pkt.WindowID);
    LOG(LOG_VERBOSE, "[Callback] onContainerClose - window: ", (int)pkt.WindowID,
        " type: ", (int)pkt.ContainerType, " server=", (int)pkt.ServerSide);
}

void CallbackManager::onInventoryContent(ConnectInstance* m_session, const std::vector<uint8_t>& packet) {
    InventoryContent pkt;
    pkt.Deserializ(packet);
    const size_t nslots = pkt.Slots.size();
    // 右值重载：直接把 pkt.Slots 移进镜像，省掉一次「36 格 × Extra」深拷贝。
    // 返回值 = 内容确实变了：没变就没必要再算一遍手持（重播要查镜像 + 比较字段）。
    const bool contentChanged =
        BlockDataStore::StoreContainerContent(static_cast<uint8_t>(pkt.WindowID),
                                              std::move(pkt.Slots),
                                              pkt.ContainerID,
                                              pkt.HasDynamicContainerID,
                                              pkt.DynamicContainerID);
    if (pkt.WindowID == BlockDataStore::kWindowPlayerInventory && contentChanged) EngineResyncHeldItem();   // 窗口 0 = 玩家背包
    LOG(LOG_VERBOSE, "[Callback] onInventoryContent - window: ", (int)pkt.WindowID,
        " slots: ", (int)nslots, " containerId: ", (int)pkt.ContainerID,
        " dyn=", pkt.HasDynamicContainerID ? (int)pkt.DynamicContainerID : -1);
}

// ItemStackResponse(148)：本进程不缓存该包本身，只把它转交给 NeoLib 里「正在等这条响应」
// 的事务（DropItemFromHotBar / RenameItemWithAnvil）。没有等待方时 NeoLib 内部直接丢弃。
// 解析放在 NeoLib.cpp（`NeoOnItemStackResponsePacket`），避免 C API 头文件依赖包结构定义。
void CallbackManager::onItemStackResponse(ConnectInstance* m_session, const std::vector<uint8_t>& packet) {
    if (packet.empty()) return;
    NeoOnItemStackResponsePacket(packet.data(), (int32_t)packet.size());
}

// InventorySlot(50)：服务端**单格**改动（清背包 / 拾取 / 其它玩家动容器 / 装备切换…）。
// 必须同步进 BlockDataStore：镜像原先只由 ContainerSetContent(49) 全量刷新，
// 单个槽位的变化全部丢失 ⇒ 实测「背包早已清空，镜像仍报 36 格全满」。
void CallbackManager::onInventorySlot(ConnectInstance* m_session, const std::vector<uint8_t>& packet) {
    if (packet.empty()) return;
    InventorySlot pkt;
    pkt.Deserializ(packet);
    if (pkt.Slot < 0) return;
    BlockDataStore::SetSlot(static_cast<uint8_t>(pkt.WindowID & 0xFF),
                            static_cast<uint8_t>(pkt.Slot & 0xFF),
                            pkt.Item);
    if ((pkt.WindowID & 0xFF) == BlockDataStore::kWindowPlayerInventory) EngineResyncHeldItem();   // 窗口 0 = 玩家背包
}

// PlayerHotBar(48) 入站：服务端**权威**的当前选中槽回执。
// 我们发 48 切槽后，服务端处理完会回一条同样内容（实测 80–120ms，偶尔校正槽位）。
// setHeldItem 在发包后等这条回执再继续，避免 /enchant 落在旧槽上。
void CallbackManager::onPlayerHotBar(ConnectInstance* m_session, const std::vector<uint8_t>& packet) {
    (void)m_session;
    if (packet.empty()) return;
    PlayerHotBar pkt;
    pkt.Deserializ(packet);
    EngineOnServerHotBar(pkt.SelectedSlot, pkt.SelectSlot);
    LOG(LOG_VERBOSE, "[Callback] PlayerHotBar echo slot=", pkt.SelectedSlot,
        " window=", (int)pkt.WindowID, " select=", (int)pkt.SelectSlot);
}

// Event(65) 入站：服务端的事件回执（常加载 add/remove、gamerule、list ...）。
// 唯一能证明 tickingarea add 生效的通道 —— 该命令没有 CommandOutput 回执。
// 这里在底层把包体解析成计数，Python 通过 engine.ev65Counts() 直接读，
// 不再自己扫字节（原实现按 args[0] 取 bytes 下标拿到整数，isinstance 直接失败）。
void CallbackManager::onEvent(ConnectInstance* m_session, const std::vector<uint8_t>& packet) {
    (void)m_session;
    if (packet.empty()) return;
    EngineOnEventPacket(packet.data(), packet.size());
}

// 服务端用 normal 事务(30)通知「物品进/出某个槽」（捡起、丢弃、交换）。
// 不解析这条，镜像只会由 49/50 刷新，地面捡起的东西永远不进镜像。
// 线格式逐字段对照 FFM InventoryTransaction.Marshal + InventoryAction.Marshal。
void CallbackManager::onInventoryTransaction(ConnectInstance* m_session, const std::vector<uint8_t>& packet) {
    (void)m_session;
    if (packet.empty()) return;
    BinaryReader br(packet.data(), packet.size(), BinaryReader::borrow);
    int32_t legacy = br.ReadZigZag32();
    if (legacy != 0) return;   // legacy 事务：本工程不发也不解析
    br.ReadVarUInt();          // transaction type（0=normal 等）
    uint64_t nact = br.ReadVarUInt();
    if (nact > 64) nact = 64;
    bool changed = false;
    for (uint64_t i = 0; i < nact && br.remaining() > 0; ++i) {
        uint32_t src = br.ReadVarUInt();
        int32_t win = 0;
        if (src == 0 || src == 99999) win = br.ReadZigZag32();
        else if (src == 2) br.ReadVarUInt();   // world source flags
        uint32_t slot = br.ReadVarUInt();
        SlotItem oldItem{}, newItem{};
        pkt_io::ReadItem(br, oldItem);
        pkt_io::ReadItem(br, newItem);
        if (src == 3) continue;   // creative 源不写镜像
        if (win == 0 && slot < 36) {
            BlockDataStore::SetSlot(0, static_cast<uint8_t>(slot), newItem);
            changed = true;
        }
    }
    if (changed) EngineResyncHeldItem();
}

// UpdateBlock(21)：服务端单格方块改动。写进子区块缓存，否则「机器人进服之后才放下的
// 箱子/铁砧」在那块坐标上永远是空气（TryGetCachedBlock 对已缓存子区块里查不到的坐标
// 直接判定为空气），.界面附魔 扫描就会报「扫描不到 (7,0,3) 的方块」。
void CallbackManager::onUpdateBlock(ConnectInstance* m_session, const std::vector<uint8_t>& packet) {
    if (packet.empty()) return;
    UpdateBlock pkt;
    pkt.Deserializ(packet);
    // 只处理 layer 0（主方块层）；截图/多层结构（layer 1+）不进地形缓存。
    if (pkt.Layer != 0) return;
    SubChunkClient::SetCachedBlock(pkt.X, pkt.Y, pkt.Z, pkt.BlockRuntimeID);
}

// UpdateSubChunkBlocks(172)：服务端把「子区块内的批量方块变化」推给**观察者**。
// 线格式与「position 是世界绝对坐标」的约定见 Packets/UpdateSubChunkBlocks.h。
void CallbackManager::onUpdateSubChunkBlocks(ConnectInstance* m_session, const std::vector<uint8_t>& packet) {
    if (packet.empty()) return;
    UpdateSubChunkBlocks pkt;
    pkt.Deserializ(packet);
    for (size_t i = 0; i < pkt.Blocks.size(); ++i) {
        const BlockUpdateEntry& e = pkt.Blocks[i];
        SubChunkClient::SetCachedBlock(e.X, e.Y, e.Z, e.RuntimeID);
    }
    // extra 是附加层（水 / 雪等）：同样按坐标覆盖写，不会把主方块层写坏。
    for (size_t i = 0; i < pkt.Extra.size(); ++i) {
        const BlockUpdateEntry& e = pkt.Extra[i];
        SubChunkClient::SetCachedBlock(e.X, e.Y, e.Z, e.RuntimeID);
    }
    LOG(LOG_VERBOSE, "[Callback] onUpdateSubChunkBlocks subchunk=(", pkt.SubChunkX, ",",
        pkt.SubChunkY, ",", pkt.SubChunkZ, ") blocks=", (int)pkt.Blocks.size(),
        " extra=", (int)pkt.Extra.size());
}

void CallbackManager::onBlockActorData(ConnectInstance* m_session, const std::vector<uint8_t>& packet) {
    BlockActorData pkt;
    pkt.Deserializ(packet);
    BlockDataStore::StoreBlockActor(pkt.Position, pkt.RawNBT, pkt.NBTFields);
    // 方块实体 NBT 是「真实物品名」的唯一来源（槽位里只有数字 NetworkID），排查容器内容时
    // 需要看到它到没到、里面的 Items 有几个；容器每动一格都可能来一条，故只留调试级。
    {
        std::map<std::string, std::string>::const_iterator itCnt = pkt.NBTFields.find("Items");
        std::map<std::string, std::string>::const_iterator itNm  = pkt.NBTFields.find("Items.[0].Name");
        LOG(LOG_VERBOSE, "[Callback] onBlockActorData - pos=", pkt.Position.x, ",", pkt.Position.y, ",",
            pkt.Position.z, " nbt=", (int)pkt.RawNBT.size(),
            " items=", (itCnt != pkt.NBTFields.end() ? itCnt->second.c_str() : "-"),
            " first=", (itNm != pkt.NBTFields.end() ? itNm->second.c_str() : "-"));
    }
}
void CallbackManager::onSubChunk(ConnectInstance* m_session, const std::vector<uint8_t>& packet)
{
    SubChunkClient::OnPacket(packet);
}
// ClientCacheMissResponse(136)：进服时 LevelChunk 只给 blob 哈希，真正的块数据走这里补发。
// 载荷只是「一段子区块字节」、不带坐标，坐标由之后引用该 blob 的 SubChunkRequest 条目给出。
void CallbackManager::onClientCacheMissResponse(ConnectInstance*,
                                                const std::vector<uint8_t>& packet)
{
    SubChunkClient::HandleClientCacheMissResponse(packet);
}

// M47：结构模板数据响应（133）。与 onItemStackResponse 同口径 —— 只把**负载**
//（不含包 ID 的 varint 前缀）转交给等待方，解析放在等待方的实现里。
// 没人等时 OnResponsePacket 内部直接丢弃，不做任何缓存（结构数据体积大且一次性）。
void CallbackManager::onStructureTemplateDataResponse(ConnectInstance* m_session,
                                                      const std::vector<uint8_t>& packet)
{
    if (packet.empty()) return;
    StructureRequestManager::OnResponsePacket(packet.data(), static_cast<int32_t>(packet.size()));
}

// 此前这三个处理器与新版头文件口径一致地「只声明、不注册」，函数体是空实现 ——

void CallbackManager::onIDSetHealth(ConnectInstance*, const std::vector<uint8_t>& packet)
{
    ClientState::SetHealth h;
    if (!ClientState::ParseSetHealth(packet, h)) {
        LOG(LOG_WARN, "[Callback] onIDSetHealth: malformed payload, size=", packet.size());
        return;
    }
    // air 传 -1：SetHealth(42) 只携带血量；氧气值由 UpdateAttributes / PlayerAuthInput 维护。
    // NeoSetLocalPlayerHealth 的约定是 <0 表示「不改该字段」，这里必须遵守，
    // 否则每次服务端同步血量都会把氧气值清零。
    NeoSetLocalPlayerHealth(static_cast<double>(h.Health), -1);
    LOG(LOG_VERBOSE, "[Callback] onIDSetHealth - health=", h.Health);
}

void CallbackManager::onIDUpdatePlayerGameType(ConnectInstance*, const std::vector<uint8_t>& packet)
{
    ClientState::UpdatePlayerGameType g;
    if (!ClientState::ParseUpdatePlayerGameType(packet, g)) {
        LOG(LOG_WARN, "[Callback] onIDUpdatePlayerGameType: malformed payload, size=", packet.size());
        return;
    }
    // UpdatePlayerGameType(151) 与 SetPlayerGameType(62) 的唯一差别：前者带 PlayerUniqueID，
    const int64_t self = NeoGetLocalPlayerUniqueId();
    if (self != 0 && g.PlayerUniqueID == self) {
        NeoSetLocalPlayerGameMode(g.GameType);
        LOG(LOG_INFO, "[Callback] onIDUpdatePlayerGameType - self gamemode=", g.GameType);
    } else {
        LOG(LOG_VERBOSE, "[Callback] onIDUpdatePlayerGameType - other uid=",
            (long long)g.PlayerUniqueID, " gamemode=", g.GameType, " (not self, ignored)");
    }
}

// 规格来源：prism-toolbox-bot 的 TPS 计算器（bot-apk/bot_conn.go 的 handleSetTime，
// :529-563）。该实现自述「算法参考 ToolDelta 前置-TPS计算器」，即：
// （完整说明见 _comment_backup 同名文件）
void CallbackManager::onIDSetTime(ConnectInstance*, const std::vector<uint8_t>& packet) {
    SetTime st;
    st.Deserializ(packet);
    // 高精度口径（1s 滑动窗口 + instant/ewma/min/max）全部在 NeoLib 内维护：
    // 首包基线、回绕重置、单间隔/窗口计算见 NeoPushServerTickSample。
    NeoPushServerTickSample(st.Time);
}

// 区块处理：把载荷转交 SubChunkClient 的整段 NBT 解析。
//   IDLevelChunk(58) -> HandleLevelChunk（解析 blob 哈希，回 ClientCacheBlobStatus(135)）
void CallbackManager::onLevelChunk(ConnectInstance*, const std::vector<uint8_t>& packet)
{
    SubChunkClient::HandleLevelChunk(packet);
}
// 规格来源：prism-toolbox-bot 的 Fly API（bot-apk/fly.go 的 startHeartbeat）。
// 那套实现自带一条 50ms 心跳 goroutine；本工程**已经有**唯一的 20 TPS 心跳
// （完整说明见 _comment_backup 同名文件）

// `*_raw` 镜像位以**网易/FFM/pre-transfer 口径**为基准记下来（官方口径 = 该值 - 1）。
// 两套口径都缺现场证据，故由调用方显式选择，不猜。
enum FlyRawIndex {
    kFlyRawJumpReleased  = 60,
    kFlyRawJumpPressed   = 61,
    kFlyRawJumpCurrent   = 62,
    kFlyRawSneakReleased = 63,
    kFlyRawSneakPressed  = 64,
    kFlyRawSneakCurrent  = 65,
};

// 返回该镜像位在当前口径下的位号，-1 = 本口径下不发。
static int flyRawBit(int mode, int neteaseIndex) {
    if (mode == 1) return neteaseIndex;          // 网易 / FFM / pre-transfer
    if (mode == 2) return neteaseIndex - 1;      // 官方 1.21.120 JSON
    return -1;                                    // 0 = 关闭（默认）
}

static void applyFlyInput(PlayerAuthInput& a, LocalPlayer* lp) {
    // 一次加锁完成「推进自动松开 / 手势 / 平滑旋转」并取本帧快照。
    const FlyState f = lp->FlyTickAdvance();

    // Serializ() 把 inputData 折成位集合（|= 1<<idx），所以顺序无所谓，
    // 但不能让同一个位在一个包里出现两次（vector 会白白变长）。
    auto add = [&a](PlayerAuthInputData d) {
        if (std::find(a.inputData.begin(), a.inputData.end(), d) == a.inputData.end()) {
            a.inputData.push_back(d);
        }
    };
    auto addRaw = [&add](int bit) {
        if (bit >= 0) add((PlayerAuthInputData)bit);
    };

    // 是否处于飞行态。与 fly.go 同思路但更稳：它用 isFlying（会被 UpdateAbilities
    // 覆盖）判分支、用 flyRequested（我方意图）判心跳标志；这里把两者取并集 ——
    const bool flying = f.requested || (GetClientIsFlying() != 0);

    // ── 1) 起降手势（"双击跳"）：三步，每步 kFlyGestureHoldTicks(6) 个 tick = 300ms ──
    //    第 1、2 步都带 jump_down + jumping，第 3 步是释放；两次跳跃必须隔开，
    //    否则服务端把第一步当成一次普通跳跃、翻不了飞行状态。
    if (f.gestureStep != 0) {
        const PlayerAuthInputData flyFlag = (PlayerAuthInputData)f.gestureFlyFlag;
        if (f.gestureStep == 1) {
            add(JUMP_DOWN);
            add(JUMPING);
            addRaw(flyRawBit(Params::fly_raw_flags_mode, kFlyRawJumpPressed));
        } else if (f.gestureStep == 2) {
            add(JUMP_DOWN);
            add(JUMPING);
            addRaw(flyRawBit(Params::fly_raw_flags_mode, kFlyRawJumpCurrent));
        } else {
            addRaw(flyRawBit(Params::fly_raw_flags_mode, kFlyRawJumpReleased));
        }
        add(flyFlag);   // START_FLYING(42) / STOP_FLYING(43)
    }

    // ── 2) 跳跃 / 上升 与 潜行 / 下降：按是否在飞分流 ──
    //    飞行时跳跃=上升(WantUp+Ascend)、潜行=下降(WantDown+Descend)；
    //    地面时跳跃=真跳跃、潜行=真潜行（潜行要整组位，缺一个按住不生效）。
    if (f.holdJump) {
        if (flying) {
            add(WANT_UP);
            add(ASCEND);
        } else {
            add(JUMPING);
            add(JUMP_DOWN);
            addRaw(flyRawBit(Params::fly_raw_flags_mode, kFlyRawJumpPressed));
            addRaw(flyRawBit(Params::fly_raw_flags_mode, kFlyRawJumpCurrent));
        }
    }
    if (f.holdSneak) {
        if (flying) {
            add(WANT_DOWN);
            add(DESCEND);
        } else {
            add(START_SNEAKING);
            add(SNEAKING);
            add(SNEAK_DOWN);
            addRaw(flyRawBit(Params::fly_raw_flags_mode, kFlyRawSneakPressed));
            addRaw(flyRawBit(Params::fly_raw_flags_mode, kFlyRawSneakCurrent));
        }
    }
    // 松开潜行的那一帧补一次 StopSneaking（fly.go 的 SneakStop/Down 都这么做：
    // 只把 SNEAKING 位撤掉，服务端在创造模式下未必解除潜行态）。
    if (f.sneakReleaseEdge) {
        add(STOP_SNEAKING);
        addRaw(flyRawBit(Params::fly_raw_flags_mode, kFlyRawSneakReleased));
    }

    // ── 3) 持续移动：方向位 + MoveVector ──
    //    runLoopAuthInput 把 MoveVector 硬写成 0（改造前无持续移动能力），
    //    这里按飞行层的设置覆盖它 —— 位置仍由服务端回传，本地不模拟步进。
    if (f.moveFlags != 0 || f.moveVec.x != 0.0f || f.moveVec.y != 0.0f) {
        for (int i = 0; i < 32; ++i) {
            if ((f.moveFlags >> i) & 1u) add((PlayerAuthInputData)i);
        }
        a.MoveVector = f.moveVec;
    }

    // ── 4) 平滑旋转进行中：覆盖本帧朝向（a.headRotation 在本函数之前已从
    //       lp->headRotation 拷过一次，所以必须在这里覆盖才有意义）──
    if (f.rotateActive) {
        a.headRotation = Vec2{ f.rotPitch, f.rotYaw };
        a.headYaw = f.rotYaw;
    }

    // ── 5) 飞行维持位：每个心跳都带 START_FLYING，防止 UpdateAbilities 覆盖后
    //       飞行态被服务端取消（fly.go 的 flyRequested 就是干这个的）──
    if (f.requested) add(START_FLYING);
}

void CallbackManager::runLoopAuthInput(ClientInstance* ctx)
{
    // 每 tick 执行一次（50ms 心跳）。getLocalPlayer() 虽为内联访问，但本函数内
    // 重复调用 10 余次且语义上始终指向同一对象，开头取一次裸指针复用，意图更清晰，
    // 也顺带消除空指针解引用风险。
    LocalPlayer* lp = ctx->getLocalPlayer();
    // 判空：覆盖异常启动/释放竞态窗口（原代码无保护，空指针解引用直接崩）。
    // 注意：lp 为空时尚未触碰任何状态，直接返回无副作用。
    if (!lp) return;
    // 坐标从未被写过（Reset 之后、StartGame 之前）时**不上报**：此刻 position 还是
    // ⚠ 判据用 HasPositionEverSetDirect()，不能只用 IsPositionAvailableDirect()：
    if (!lp->IsPositionAvailableDirect() && !lp->HasPositionEverSetDirect()) return;
    PlayerAuthInput a;
    // ── 姿态三件套 + 「上次已上报坐标」基线：同一把锁下读与写 ──
    // ① 姿态：写侧是 Python 线程（py_prism_game.cpp 的 prism.rotate / prism.stop_move），
// （完整说明见 _comment_backup 同名文件）
    {
        static std::mutex s_reportMutex;
        static Vec3     s_lastReportedPos{};
        static int64_t  s_lastReportedRuntimeID = 0;
        std::lock_guard<std::mutex> reportLk(s_reportMutex);
        Vec2  headRot{};
        Vec3  pos{};
        float headYaw = 0.0f;
        lp->GetPoseDirect(headRot, pos, headYaw);
        a.headRotation = headRot;
        a.position     = pos;
        a.headYaw      = headYaw;
        // ── delta：协议定义 = 本帧坐标 − 上一帧**已上报**坐标 ──
        const int64_t runtimeIDNow = lp->GetEntityRuntimeIDDirect();
        if (runtimeIDNow != s_lastReportedRuntimeID) {
            s_lastReportedRuntimeID = runtimeIDNow;
            s_lastReportedPos = a.position;
        }
        a.delta = Vec3{ a.position.x - s_lastReportedPos.x,
                        a.position.y - s_lastReportedPos.y,
                        a.position.z - s_lastReportedPos.z };
        s_lastReportedPos = a.position;
    }
    a.MoveVector.x = 0;
    a.MoveVector.y = 0;
    // 合并为一次加锁（本轮性能优化）：原来是 snapshotInput() + removeInput() 两次加锁。
    // ⚠ 顺序必须是「先取快照、再 erase」—— 与本调用点改造前逐字一致：
    //   上面这一帧要带上 HANDLED_TELEPORT 标记，erase 只影响**下一帧**。
    a.inputData = lp->snapshotInputAndRemove(HANDLED_TELEPORT);
    //a.inputData.push_back((PlayerAuthInputData)0x18);
    //a.inputData.push_back((PlayerAuthInputData)0x31);
    //a.inputData.push_back((PlayerAuthInputData)0x33);
    a.inputMode = MOUSE;
    a.playMode = 0;
    a.interactionModel = 0;   // 必须显式赋值：未初始化(Release 下随机)会写入垃圾 varint，导致 auth input 后续字段解析错位、整包被服务器丢弃
    a.interactPitch = 0;
    a.interactYaw = 0;
    a.Tick = ctx->getTick();
    a.bypassMoveVector = false;
    a.analogueMoveVector = Vec2();
    a.cameraOrientation = Vec3();
    a.rawMoveVector = Vec2();
    a.cameraDeparted = false;
    a.thirdPersonPerspective = 0;
    a.playerRotationToCamera = 0;

    if (lp->ConsumeReadyPosDeltaDirty())   // S48：读+清合并为一次加锁（原来是两步裸访问）
    {
        a.readyPosDeltaDirty = true;
        a.resetPosition = true;
    }
    else
    {
        a.readyPosDeltaDirty = false;
        a.resetPosition = false;
    }
    // ⚠ 恒 true 等于每一包都在告诉服务端「我站在地面上」，服务端因此不会给机器人施加
    // ⚠ 默认**关**：本轮不改变已达标的现有行为，由插件按场景用 tools.pos_gravity() 打开。
    a.isOnGround = Params::pos_gravity ? lp->GetOnGroundDirect() : true;   // S48：加锁读
    // ⚠ 默认关（Params::fly_enabled == false）—— 关闭时这一行不执行，本包与改造前
    //   逐字节一致；守门器 tools/_audit_fly.py 的不变量 OFF 钉死这一点。
    if (Params::fly_enabled) applyFlyInput(a, lp);
    // 判空 + 持有引用：连接失败或主动断开的竞态窗口里连接可能为空，解引用即崩。
    // ⚠ 必须用 getInstanceShared()：本函数默认配置下由**插件线程**经
    std::shared_ptr<ConnectInstance> conn = ctx->getInstanceShared();
    if (!conn) return;
    conn->WritePacket(a);
}

//  原生状态填充回调实现
// 把服务端下发的状态写进 NeoLib 原生状态存储，使 neolib / tooldelta / prism
// 的查询类 API 真正可用。

// UpdateAbilities(187) -> 玩家能力位（本类无 Deserializ，手工解析）。
void CallbackManager::onUpdateAbilities(ConnectInstance* m_session, const std::vector<uint8_t>& packet) {
    if (packet.size() < 4) return;
    BinaryReader br(packet.data(), packet.size(), BinaryReader::borrow);
    int64_t euid = br.ReadInt64();
    uint8_t playerPerm = br.ReadUInt8();
    uint8_t cmdPerm = br.ReadUInt8();
    uint32_t layerCount = 0;
    br.ReadVarUInt32(layerCount);
    if (layerCount > 16) layerCount = 16;   // 异常包防护

    uint32_t abilities = 0;
    for (uint32_t i = 0; i < layerCount; i++) {
        br.ReadUInt16();                 // Type (lu16)
        const uint32_t ab = br.ReadUInt32();
        br.ReadUInt32();                 // Values (lu32)
        br.ReadFloat();                   // FlySpeed
        br.ReadFloat();                   // VerticalFlySpeed
        br.ReadFloat();                   // WalkSpeed
        abilities |= ab;
    }

    NeoSetPlayerAbilitiesByEntity(euid, abilities, playerPerm, cmdPerm);
    // 为本地玩家）。此前 flags 的 LF_FLYING/LF_MAY_FLY/LF_INVULNERABLE 没有任何写入点，
    // neolib.get_client_is_flying() 恒返回 0。这是 [fly] 域判定「当前是否在飞」的数据源。
    NeoSetLocalPlayerAbilityFlags(euid, abilities);
    LOG(LOG_VERBOSE, "[Callback] onUpdateAbilities euid=", (long long)euid,
        " abilities=0x", abilities, " cmdPerm=", (int)cmdPerm);
}

// UpdateAttributes(29) -> 实体/玩家血量
void CallbackManager::onUpdateAttributes(ConnectInstance* m_session, const std::vector<uint8_t>& packet) {
    UpdateAttributes pkt;
    pkt.Deserializ(packet);
    for (const auto& kv : pkt.Attributes) {
        // Bedrock 属性名：minecraft:health / minecraft:absorption ...
        if (kv.first == "minecraft:health") {
            NeoSetEntityHealth(pkt.EntityUniqueID, kv.second);
            LOG(LOG_VERBOSE, "[Callback] onUpdateAttributes rid=",
                (long long)pkt.EntityUniqueID, " health=", kv.second);
            return;
        }
    }
    (void)m_session;
}

// SetActorData(39) -> 实体元数据（增量下发）入 ActorDataStore。
// 解析失败只记日志：元数据不是进服必需，不能因为一个畸形包影响其它回调。
void CallbackManager::onSetActorData(ConnectInstance* m_session, const std::vector<uint8_t>& packet) {
    (void)m_session;
    SetActorData pkt;
    pkt.Deserializ(packet);
    if (!pkt.Parsed) {
        LOG(LOG_VERBOSE, "[Callback] onSetActorData parse failed: ", pkt.Error);
        return;
    }
    ActorDataStore::Store(pkt);
    LOG(LOG_VERBOSE, "[Callback] onSetActorData rid=", (long long)pkt.EntityRuntimeID,
        " keys=", pkt.Metadata.size(), " tick=", (long long)pkt.Tick);
}

// SetPlayerGameType(62) -> 本地游戏模式，线格式 io.Varint32(GameType) 即 **zigzag32**（手工解析）。
void CallbackManager::onSetPlayerGameType(ConnectInstance* m_session, const std::vector<uint8_t>& packet) {
    if (packet.empty()) return;
    BinaryReader br(packet.data(), packet.size(), BinaryReader::borrow);
    int32_t gameType = static_cast<int32_t>(br.ReadZigZag32());
    NeoSetLocalPlayerGameMode(gameType);
    LOG(LOG_VERBOSE, "[Callback] onSetPlayerGameType gameType=", gameType);
}

// AddActor(13) -> 非玩家实体（手工解析前缀字段，属性/元数据段不解析）。
// add_actor.go：Varint64(EntityUniqueID) <- zigzag64；Varuint64(EntityRuntimeID) <- 纯 LEB128；
// String(EntityType) Vec3(Position) Vec3(Velocity) Float32(Pitch/Yaw/HeadYaw) ...
void CallbackManager::onAddActor(ConnectInstance* m_session, const std::vector<uint8_t>& packet) {
    if (packet.size() < 8) return;
    BinaryReader br(packet.data(), packet.size(), BinaryReader::borrow);
    int64_t euid = static_cast<int64_t>(br.ReadZigZag64());
    int64_t rid = static_cast<int64_t>(br.ReadVarUInt64());

    std::string type;
    br.ReadStringUTF(type);

    Vec3 pos = br.ReadVec3();
    br.ReadVec3();                 // Velocity
    float pitch = br.ReadFloat();
    float yaw = br.ReadFloat();

    if (euid == 0) return;
    NeoUpsertEntity(euid, rid, type.c_str(), pos.x, pos.y, pos.z, yaw, pitch);
    neolib_notify_entity_spawn(euid, rid, type.c_str());
    LOG(LOG_VERBOSE, "[Callback] onAddActor euid=", (long long)euid,
        " rid=", (long long)rid, " type=", type);
}

// RemoveActor(14) -> 实体消失
void CallbackManager::onRemoveActor(ConnectInstance* m_session, const std::vector<uint8_t>& packet) {
    BinaryReader br(packet.data(), packet.size(), BinaryReader::borrow);
    int64_t euid = static_cast<int64_t>(br.ReadZigZag64());

    // RemoveActor pkt;
    // pkt.Deserializ(packet);
    NeoRemoveEntity(euid);
    neolib_notify_entity_despawn(euid);
    LOG(LOG_VERBOSE, "[Callback] onRemoveActor euid=", (long long)euid);
}

// ChunkRadiusUpdated(70)
void CallbackManager::onChunkRadiusUpdated(ConnectInstance* m_session, const std::vector<uint8_t>& packet) {
    ChunkRadiusUpdated pkt;
    pkt.Deserializ(packet);
    neolib_notify_chunk_radius_updated(pkt.Radius);
    // 进服收尾的第二半条件（见 tryFinaliseSpawn）。本回调因此**不能**再挂在
    // --no-extra-callbacks 开关后面：进服序列依赖它，见 ClientInstance.h 的无条件注册段。
    if (m_session) {
        m_session->chunkRadiusSeen.store(true, std::memory_order_relaxed);
        tryFinaliseSpawn(m_session);
    }
}

// ChangeDimension(61)
// ② **回执**，否则后续机器人动作被拦；③ 发维度变更事件。
void CallbackManager::onChangeDimension(ConnectInstance* m_session, const std::vector<uint8_t>& packet) {
    ChangeDimension pkt;
    pkt.Deserializ(packet);
    // 维度切换后，本地玩家位置由新维度的坐标重置
    NeoSetLocalPlayerPos(pkt.Position.x, pkt.Position.y, pkt.Position.z, pkt.Dimension);
    // 形参是 uint8_t：显式收窄，避免 int -> uint8_t 的隐式转换告警（属「我方应根治」那一类）
    neolib_notify_dimension_changed(static_cast<uint8_t>(pkt.Dimension), pkt.Respawn,
                                    pkt.Position.x, pkt.Position.y, pkt.Position.z);
    LOG(LOG_VERBOSE, "[Callback] onChangeDimension dimension=", pkt.Dimension,
        " respawn=", (pkt.Respawn ? 1 : 0),
        " loadingScreenID=", (pkt.HasLoadingScreenID ? (long long)pkt.LoadingScreenID : -1),
        " pos=", pkt.Position.x, ",", pkt.Position.y, ",", pkt.Position.z);

    if (!m_session) return;

    // 回执的第二个包要带本地玩家的运行时 ID；拿不到就整个回执都不发 ——
    // 只发 start/end 而不发 ack 是「半套」，服务端仍然不会解除拦截，徒增噪声。
    LocalPlayer* lp = get_local_player_or_null(m_session);
    if (!lp) {
        LOG(LOG_WARN, "[Callback] onChangeDimension: local player not ready, skip dimension-change ACK");
        return;
    }

    // ★ 本地玩家位置也要跟着重置：改造前本函数**只**写 neolib 状态存储（上面那行），
    lp->SetPosition(pkt.Position, true);

    // ⚠⚠ 加载屏只「回」服务端**确实开过**的那个屏。判据 = 本包带没带 loading_screen_id
    PlayerAction ack;
    ack.EntityRuntimeID = static_cast<uint64_t>(lp->EntityRuntimeID);
    ack.ActionType = 14;   // dimension_change_ack（协议 JSON 的 Action 映射）
    ack.BlockFace = 0;

    if (pkt.HasLoadingScreenID) {
        // 发包次序与 FFM 逐字节对齐：start -> ack -> end
        ServerboundLoadingScreen startScreen;
        startScreen.Type = ServerboundLoadingScreen::LoadingScreenTypeStart;
        startScreen.HasLoadingScreenID = true;
        startScreen.LoadingScreenID = pkt.LoadingScreenID;
        m_session->WritePacket(startScreen);

        m_session->WritePacket(ack);

        ServerboundLoadingScreen endScreen;
        endScreen.Type = ServerboundLoadingScreen::LoadingScreenTypeEnd;
        endScreen.HasLoadingScreenID = true;
        endScreen.LoadingScreenID = pkt.LoadingScreenID;
        m_session->WritePacket(endScreen);

        LOG(LOG_SERVER, "[Callback] Dimension-change ACK sent (server opened screen -> start + ack + end echoed), "
            "loadingScreenID=", (long long)pkt.LoadingScreenID);
    } else {
        m_session->WritePacket(ack);
        LOG(LOG_SERVER, "[Callback] Dimension-change ACK sent (server opened NO screen -> ack only), "
            "loadingScreenID=-1");
    }
}
