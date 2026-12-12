// NeoLib.cpp - NeoLib C API 的**原生实现**
//  本文件不加载任何外部动态库（neomega_windows_amd64.dll 已移除）。
// （完整说明见 _comment_backup 同名文件）

#include "NeoLib.h"
#include "ClientInstance.h"
#include "LocalPlayer.h"
#include "BlockRegistry.h"
#include "SubChunkClient.h"
#include "SubChunkCodec.h"       // TranslateChunkNBT：子区块载荷的解码/重编码（第 68 轮）
#include "SettingsCommand.h"
#include "CommandRequest.h"
#include "PyRpc.h"
#include "Text.h"
#include "TimeUtils.h"           // NowSec()：全工程唯一的单调时钟实现
#include "PlayerAction.h"
#include "PlayerHotBar.h"        // 切快捷栏选中槽（M25：UseHotbarItem / DropItemFromHotBar 的前置）
#include "InventoryTransaction.h"// click_air / click_block 事务（M25）
#include "ItemStackRequest.h"    // 物品堆栈事务请求（M25）
#include "ItemStackResponse.h"   // 物品堆栈事务响应（M25）
#include "CommandBlockUpdate.h"  // PlaceCommandBlock（M25）
#include "BlockDataStore.h"      // 背包 / 容器窗口镜像（M25）
#include "BlockActorData.h"      // M48：客户端 -> 服务端写方块实体 NBT 的主路径
#include "ContainerClose.h"      // 开铁砧窗前先关掉本客户端残留的容器窗口
#include "LecternUpdate.h"       // M48：讲台页码
#include "StructureBlockUpdate.h"// M48：结构方块
#include "PlayerToggleCrafterSlotRequest.h"  // M48：合成器禁用槽位
#include "BlockNbtBuilder.h"     // M48：十类方块 NBT 拼装（JSON -> nbt::Tag）
#include "StructureRequestManager.h"  // M47：132/133 结构请求（读方块实体 NBT 的唯一路径）
#include "ActorDataStore.h"           // SetActorData(39) 元数据累计缓存（本轮新增）
#include <json/json.h>                // Json::StreamWriterBuilder（复合标签元数据的紧凑串输出）
#include <cstdlib>                    // std::malloc（char* 返回约定：调用方 free）
#include "Logger.h"

#include <sstream>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdarg.h>
#include <vector>
#include <array>
#include <map>
#include <set>
#include <deque>
#include <list>
#include <string>
#include <algorithm>
#include <mutex>
#include <thread>                // RenameItemWithAnvil 等窗口到达（M25）
#include <json/json.h>           // NBT -> JSON / 状态导出
#include <condition_variable>
#include <chrono>
#include <atomic>
#include <unordered_map>
#include <unordered_set>
#include <memory>

// 向下取整除法（方块坐标 -> 子区块坐标，负数必须向下取整）
static inline int64_t floor_div(int64_t a, int64_t b) {
    int64_t q = a / b;
    if ((a % b != 0) && ((a < 0) != (b < 0))) --q;
    return q;
}

//  进程级互斥量 —— 本文件全部状态共用（临界区极短，仅字符串/小结构拷贝）
static std::mutex g_neoMutex;

//  分配器 / 字符串工具

// malloc + memcpy 的副本。调用方负责 free()（或 FreeMem()，二者等价）。
static char* strdup_alloc(const char* s) {
    if (!s) return nullptr;
    size_t len = strlen(s) + 1;
    char* p = (char*)malloc(len);
    if (p) memcpy(p, s, len);
    return p;
}

static char* strdup_alloc(const std::string& s) {
    return strdup_alloc(s.c_str());
}

// 定长缓冲格式化（内部使用，不返回给调用方）
static std::string fmt(const char* f, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, f);
    vsnprintf(buf, sizeof(buf), f, ap);
    va_end(ap);
    return std::string(buf);
}

// 坐标/浮点 -> JSON 数字。用「%.6f」而非 std::to_string：后者对小数位/科学计数法的行为
// 依赖实现；snprintf 在未调用 setlocale 的进程里稳定用 '.' 作小数点。
static std::string jnum(double v) {
    if (v != v) return "0";                  // NaN
    if (v > 1e15) return "1e15";
    if (v < -1e15) return "-1e15";
    char buf[64];
    snprintf(buf, sizeof(buf), "%.6f", v);
    return std::string(buf);
}

// JSON 字符串转义（含控制字符）
static std::string jstr(const std::string& s) {
    std::string o;
    o.reserve(s.size() + 8);
    o.push_back('"');
    for (size_t i = 0; i < s.size(); i++) {
        unsigned char c = (unsigned char)s[i];
        switch (c) {
        case '"':  o += "\\\""; break;
        case '\\': o += "\\\\"; break;
        case '\n': o += "\\n";  break;
        case '\r': o += "\\r";  break;
        case '\t': o += "\\t";  break;
        case '\b': o += "\\b";  break;
        case '\f': o += "\\f";  break;
        default:
            if (c < 0x20) o += fmt("\\u%04x", (unsigned)c);
            else o.push_back((char)c);
            break;
        }
    }
    o.push_back('"');
    return o;
}

// 16 字节 UUID -> 标准 36 字符带连字符形式
static std::string uuid36(const unsigned char* b16, size_t n) {
    static const char* hx = "0123456789abcdef";
    std::string hex;
    hex.reserve(32);
    for (size_t i = 0; i < n && i < 16; i++) {
        hex.push_back(hx[(b16[i] >> 4) & 0xF]);
        hex.push_back(hx[b16[i] & 0xF]);
    }
    while (hex.size() < 32) hex.push_back('0');
    std::string out;
    out.reserve(36);
    out.append(hex, 0, 8);  out.push_back('-');
    out.append(hex, 8, 4);  out.push_back('-');
    out.append(hex, 12, 4); out.push_back('-');
    out.append(hex, 16, 4); out.push_back('-');
    out.append(hex, 20, 12);
    return out;
}

static std::string upper_hex(const unsigned char* b16, size_t n) {
    static const char* hx = "0123456789ABCDEF";
    std::string o;
    for (size_t i = 0; i < n && i < 16; i++) {
        o.push_back(hx[(b16[i] >> 4) & 0xF]);
        o.push_back(hx[b16[i] & 0xF]);
    }
    return o;
}

// 只对每个未支持的功能告警一次，避免刷屏
static void warn_once(const char* what) {
    static std::mutex m;
    static std::unordered_set<std::string> seen;
    std::lock_guard<std::mutex> lk(m);
    if (seen.insert(what).second) {
        LOG(LOG_WARN, "[NeoLib] 该功能尚未原生实现（返回默认值）: ", what);
    }
}

// 定义在 Python/engine_container.cpp：背包镜像变化后重新广播机器人手持。
// ⚠ 必须放在下面匿名 namespace 之外，否则引用的是匿名命名空间成员，链接不上。
extern void EngineResyncHeldItem();
// 定义在 Python/engine_container.cpp：Python 侧最近一次服务端确认生效的选中槽。
// 开铁砧点击要用空手槽，而 C++ 背包镜像常滞后；优先用它，避免拿「实际有物品」
// 的槽去点（服务端拒绝，白等 300ms×N）。
extern int EngineConfirmedSelectedSlot();

// 定义在 Python/engine_container.cpp：服务端当前**真实选中槽**（PlayerHotBar 回包更新）。
// 点击铁砧要携带「服务端认为你现在手持的那件物品」，槽也必须是它，否则事务被判
// 客户端与服务端不同步。
extern int EngineServerSelectedSlot();

//  原生状态存储
namespace {

// ---- 本地玩家 ----
struct LocalState {
    bool    valid = false;
    int64_t entity_runtime_id = 0;
    int64_t entity_unique_id  = 0;
    // 机器人名字（neomega BotName）：进服前来自启动器 DisplayName，
    // PlayerList 到达后由服务端下发的本地玩家条目校正。
    std::string name;
    double  x = 0, y = 0, z = 0;
    double  yaw = 0, pitch = 0, head_yaw = 0;
    double  health = 20.0;
    int32_t air = 300;
    int32_t game_mode = 0;
    int32_t dimension = 0;
    int32_t dimension_prev = 0;
    int32_t client_version = 0;
    // flags 位定义见 NeoSetLocalPlayerFlags 注释
    uint32_t flags = 0;
    // 服务端实时 TPS（高精度多口径，来源 = SetTime(10)，算法见 NeoLib.h）
    bool    tps_ready = false;
    double  tps_instant = 0.0;   // 最近单间隔
    double  tps_window = 0.0;    // 1s 滑动窗口（主值）
    double  tps_ewma = 0.0;      // window 的 EWMA
    double  tps_min = 0.0;       // 窗口内 instant 最小
    double  tps_max = 0.0;       // 窗口内 instant 最大
} g_local;

// ---- flags 位 ----
enum LocalFlag {
    LF_ON_GROUND   = 1u << 0,
    LF_FLYING      = 1u << 1,
    LF_SNEAKING    = 1u << 2,
    LF_SPRINTING   = 1u << 3,
    LF_CREATIVE    = 1u << 4,
    LF_INVULNERABLE= 1u << 5,
    LF_MAY_FLY     = 1u << 6,
    // UpdateAbilities(187) 的 AB_OPERATOR 位。此前 OP 只存在 PlayerRec::is_op 里，
    // 且名字与 GetPlayerByName 对得上才查得到。PlayerList 缺失/改名/顺序颠倒时
    LF_OPERATOR    = 1u << 7,
    // 是否已经收到过 UpdateAbilities(187)。区分「确定没 OP」与「还没同步到」，
    // 否则刚进房那一小段时间 GetClientIsOp() 会把未知当成没有。
    LF_OPERATOR_SEEN = 1u << 8,
};

// ---- 玩家表 ----
struct PlayerRec {
    std::string name, uuid, xuid, platform_chat_id, skin_id, entity_metadata;
    // 设备 ID：来自 AddPlayer(12) 包尾的网易扩展字段（见 Packets/AddPlayerTail.h）。
    // 服务端自陈该值「可被随意更改，不应依赖」，故仅作透传，不参与任何判定。
    std::string device_id;
    int64_t entity_unique_id = 0;
    int64_t login_time = 0;
    int64_t runtime_id = 0;
    int32_t build_platform = 0;
    bool online = false, is_op = false, host = false, sub_client = false;
    // 存活状态：由 PyRpc/ModEventS2C/OnPlayerDie 写入（原 前置_玩家死亡检测 的 C++ 下沉）。
    // 默认 true；死亡后为 false，重生事件恢复 true。
    bool alive = true;
    // 能力位（Bedrock Ability 位序）
    uint32_t abilities = 0;
    uint32_t player_permissions = 0;
    uint32_t command_permissions = 0;
};

// 能力位索引（与 UpdateAbilities::AbilityLayer::Abilities 一致）
enum AbilityBit {
    AB_BUILD          = 0,
    AB_MINE           = 1,
    AB_DOORS_SWITCHES = 2,
    AB_OPEN_CONTAINERS= 3,
    AB_ATTACK_PLAYERS = 4,
    AB_ATTACK_MOBS    = 5,
    AB_OPERATOR       = 6,
    AB_TELEPORT       = 7,
    AB_INVULNERABLE   = 8,
    AB_FLYING         = 9,
    AB_MAY_FLY        = 10,
};

std::unordered_map<std::string, PlayerRec> g_playersByUuid;   // uuid(36) -> rec
std::unordered_map<std::string, std::string> g_uuidByName;    // name -> uuid
std::unordered_map<int64_t, std::string> g_uuidByEntityUid;   // entity_unique_id -> uuid

// ---- 实体表 ----
struct EntityRec {
    int64_t unique_id = 0;
    int64_t runtime_id = 0;
    std::string type;
    double x = 0, y = 0, z = 0, yaw = 0, pitch = 0;
    double hp = 0;
    bool alive = true;
    // 实体生命周期起点（首次登记时刻，steady_clock 秒；0 = 尚未登记）。
    // GetEntityLif 的返回 = now - spawn_steady。用 steady_clock 而非 system_clock：
    // 后者会被系统改时间/NTP 校正往回跳，算出负的存活时长。
    double spawn_steady = 0.0;
};

// 玩家实体的网络坐标是眼睛高度（见 kPlayerEyeHeight 处说明），实体表按原样存，
// 读侧按类型换算：玩家给脚位，其它实体原样（生物没有统一的眼高口径）。
static constexpr double kPlayerEyeHeight = 1.62;
static double eye_to_feet(double y) { return y - kPlayerEyeHeight; }
static double entity_feet_y(const EntityRec& e) {
    return (e.type == "minecraft:player") ? eye_to_feet(e.y) : e.y;
}

// 单调时钟秒（进程内生命周期计时专用，不受系统改时间影响）。
// 实现收敛到 Core/TimeUtils.h 的 timeutil::NowSec()，本文件不再自己读 steady_clock。
static double steady_seconds_now() {
    return timeutil::NowSec();
}

// 仅在实体**首次**进入 g_entities 时打时间戳；重复 upsert 不得刷新，否则
// 「存活时长」会退化成「距最后一次位置更新的时长」。
static void stamp_entity_spawn_locked(EntityRec& e) {
    if (e.spawn_steady <= 0.0) e.spawn_steady = steady_seconds_now();
}
std::unordered_map<int64_t, EntityRec> g_entities;            // entity_unique_id -> rec
std::unordered_map<int64_t, int64_t>   g_entityUidByRuntimeId;// runtime_id -> unique_id

// 实体表条数上限。g_entities 的插入挂在「收到带 unique_id 的包」上：
static constexpr size_t kMaxTrackedEntities = 8192;

// 取可写实体记录：已存在直接返回；是新 unique_id 且表已满则返回 nullptr，
// 由调用方放弃本次写入（读接口一律走 find，不会隐式建表）。
static EntityRec* findOrCreateEntityLocked(int64_t entity_unique_id) {
    auto it = g_entities.find(entity_unique_id);
    if (it != g_entities.end()) return &it->second;
    if (g_entities.size() >= kMaxTrackedEntities) return nullptr;
    return &g_entities[entity_unique_id];
}

// 实体换了 runtime_id 时同步两张表：只写新映射而不擦旧映射，会让
// g_entityUidByRuntimeId 留下指向同一 unique_id 的陈旧条目 —— 按旧 runtime 查询
// 仍会命中该实体，且条目永不回收（NeoRemoveEntity 只擦当前 runtime_id）。
static void bind_runtime_id_locked(EntityRec& e, int64_t runtime_id) {
    if (runtime_id == 0 || e.runtime_id == runtime_id) return;
    if (e.runtime_id != 0) {
        auto old = g_entityUidByRuntimeId.find(e.runtime_id);
        if (old != g_entityUidByRuntimeId.end() && old->second == e.unique_id)
            g_entityUidByRuntimeId.erase(old);
    }
    e.runtime_id = runtime_id;
}

// 玩家绑定引用计数（AddGPlayerUsingCount / ForceReleaseBindPlayer）。
// 语义上是「当前会话里谁被本机插件绑着」，因此必须与会话同生共死：断线时插件
static std::unordered_map<std::string, int64_t> g_playerUsingCount;

// ---- 事件队列（有界，满则丢最旧） ----
constexpr size_t kMaxQueue = 1024;

template <typename T>
void push_bounded(std::deque<T>& q, T&& v) {
    if (q.size() >= kMaxQueue) q.pop_front();
    q.push_back(std::forward<T>(v));
}

std::deque<std::string> g_chatQueue;          // {"player":..,"msg":..}
std::deque<std::string> g_cmdRespQueue;       // {"SuccessCount":N,"messages":[..]}
// 命令响应到达时唤醒等待方（prism 的等待循环用它替代固定步进 sleep）
std::condition_variable g_cmdRespCv;

// ---- 按 guid 分流的命令响应（engine.command_wait / command_exec）----
// 全局队列仍是主通道；这里只保存「发送前登记过 guid」的响应。
// 无人登记时 g_cmdGuidWatchActive 为 false，NeoPushCommandOutput 零额外开销。
std::set<std::string> g_cmdGuidWatch;
std::unordered_map<std::string, std::string> g_cmdGuidResp;
std::condition_variable g_cmdGuidCv;
std::atomic<bool> g_cmdGuidWatchActive{false};

// UUID 统一成「去掉 '-' 的小写十六进制」：发送侧可能是 36 字符带横线，
// 响应侧由 NeoUuid36FromBytes 生成，两者格式差异不应导致匹配失败。
static std::string normalize_uuid(const char* s) {
    std::string out;
    if (!s) return out;
    out.reserve(32);
    for (const char* p = s; *p; ++p) {
        const char c = *p;
        if (c == '-') continue;
        out.push_back((c >= 'A' && c <= 'F') ? (char)(c - 'A' + 'a') : c);
    }
    return out;
}
// 聊天消息到达时唤醒等待方（prism.wait_msg）
std::condition_variable g_chatCv;
bool g_listenChat = false;

// ---- 聊天等待者（ToolDelta waitMsg / ConsumeChat 语义） ----
// 与上面的有界队列不同：这里把消息直接交给「正在等待该玩家下一条聊天」的 waitMsg，
// 空 player 表示任意玩家。同一玩家只保留一个等待者，新等待者作废旧等待者。
struct ChatWaiter {
    std::string player;      // 空串 = 任意玩家
    std::string message;
    bool done = false;
    bool cancelled = false;
};
std::list<std::shared_ptr<ChatWaiter>> g_chatWaiters;
std::condition_variable g_chatWaiterCv;

// ---- 游戏设置 ----
std::unordered_map<std::string, std::string> g_settings;

// ---- 机器人信息 / 包名映射 ----
std::string g_botBasicInfo;
std::string g_botExtendInfo;
std::string g_packetNameIdMapping;

// 原 `struct OmegaEvent` / `g_omegaEvents` / `g_currentEvent` / `g_haveCurrentEvent` 与

// packet_text 的 type 取值（工程内 tools/minecraft-data_1.21.120_protocol.json 的 TextType mapper）：
constexpr uint8_t kTextTypeChat = 1;

// ---- ItemStackRequest / ItemStackResponse 事务（对应 neomega bot_action 的
struct ItemStackTxn {
    bool                                  done = false;
    // 本次事务认领的 RequestID 集合：应答按它过滤，迟到/他人的应答不会混进来。
    std::vector<int32_t>                  needIds;
    // 已经凑齐的 RequestID 个数（收包线程在锁内更新，等待方 O(1) 判断是否等完）。
    size_t                                matched = 0;
    std::vector<ItemStackResponseEntry>   responses;
};
std::shared_ptr<ItemStackTxn> g_itemStackTxn;          // 非空 = 有事务在等响应
std::condition_variable       g_itemStackCv;
std::atomic<int32_t>          g_itemRequestIDCounter{1};

// 把 std::string / 字节块转成 malloc 副本（供 FreeMem 释放）
char* dup_malloc(const std::string& s) {
    char* p = (char*)malloc(s.size() + 1);
    if (!p) return nullptr;
    memcpy(p, s.data(), s.size());
    p[s.size()] = '\0';
    return p;
}
void* bytes_malloc(const std::vector<uint8_t>& v) {
    if (v.empty()) return nullptr;
    void* p = malloc(v.size());
    if (!p) return nullptr;
    memcpy(p, v.data(), v.size());
    return p;
}
NEOBytesReturn bytes_return(const std::vector<uint8_t>& v) {
    NEOBytesReturn r;
    r.bs     = bytes_malloc(v);
    r.length = (int32_t)v.size();
    return r;
}

// ---- 包监听状态（对应 main.go 的 GAllPacketsListenerEnabled） ----
bool g_listenAllPackets = false;
// 收包热路径用的无锁快速判定（未监听时只有一次 relaxed load）
std::atomic<bool> g_listenAllPacketsAtomic{false};
std::set<int32_t> g_packetFilterDisabled;   // SetPacketFilterMode(id,false) 的集合

} // namespace

//  内部辅助：按 uuid / name 取记录（调用方须持 g_neoMutex）

static PlayerRec* findPlayerByUuidLocked(const std::string& uuid) {
    auto it = g_playersByUuid.find(uuid);
    return it == g_playersByUuid.end() ? nullptr : &it->second;
}

// 允许传入 uuid 或 name，统一解析为 uuid
static std::string resolveUuidLocked(const char* key) {
    if (!key || !*key) return std::string();
    if (g_playersByUuid.count(key)) return std::string(key);
    auto it = g_uuidByName.find(key);
    if (it != g_uuidByName.end()) return it->second;
    return std::string();
}

// 合并版查找：一次拿到玩家记录（参数可传 uuid 或 name）。
//
// （完整说明见 _comment_backup 同名文件）
static PlayerRec* findPlayerLocked(const char* key) {
    if (!key || !*key) return nullptr;
    auto it = g_playersByUuid.find(key);
    if (it != g_playersByUuid.end()) return &it->second;
    auto nit = g_uuidByName.find(key);
    if (nit == g_uuidByName.end()) return nullptr;
    auto uit = g_playersByUuid.find(nit->second);
    return uit == g_playersByUuid.end() ? nullptr : &uit->second;
}

//  原生状态写入 API 实现（供 CallbackManager / engine 调用）

extern "C" {

void NeoSetLocalPlayerIds(int64_t entity_runtime_id, int64_t entity_unique_id) {
    std::lock_guard<std::mutex> lk(g_neoMutex);
    if (entity_runtime_id != 0) g_local.entity_runtime_id = entity_runtime_id;
    if (entity_unique_id  != 0) g_local.entity_unique_id  = entity_unique_id;
    g_local.valid = true;
}

void NeoSetLocalPlayerPos(double x, double y, double z, int32_t dimension) {
    std::lock_guard<std::mutex> lk(g_neoMutex);
    g_local.x = x; g_local.y = y; g_local.z = z;
    if (dimension >= 0) g_local.dimension = dimension;
    g_local.valid = true;
}

void NeoSetLocalPlayerRot(double yaw, double pitch, double head_yaw) {
    std::lock_guard<std::mutex> lk(g_neoMutex);
    g_local.yaw = yaw; g_local.pitch = pitch; g_local.head_yaw = head_yaw;
    g_local.valid = true;
}

// MovePlayer / CorrectPlayerMovePrediction 的**合并写入**入口（本轮性能优化）。
// 传 dimension = -1 表示「不改维度」（与 NeoSetLocalPlayerPos 的约定一致）。
void NeoSetLocalPlayerOnMove(uint8_t on_ground,
                             int64_t entity_runtime_id, int64_t entity_unique_id,
                             double x, double y, double z, int32_t dimension,
                             double yaw, double pitch, double head_yaw) {
    std::lock_guard<std::mutex> lk(g_neoMutex);
    if (entity_runtime_id != 0) g_local.entity_runtime_id = entity_runtime_id;
    if (entity_unique_id  != 0) g_local.entity_unique_id  = entity_unique_id;
    g_local.x = x; g_local.y = y; g_local.z = z;
    if (dimension >= 0) g_local.dimension = dimension;
    g_local.yaw = yaw; g_local.pitch = pitch; g_local.head_yaw = head_yaw;
    if (on_ground) g_local.flags |=  LF_ON_GROUND;
    else           g_local.flags &= ~(uint32_t)LF_ON_GROUND;
    g_local.valid = true;
}

// 本地玩家 unique id 只读访问（见 NeoLib.h：C++ 内部用，不做 Python 绑定）。
// 用途 = UpdatePlayerGameType(151) 判断「服务端改的是不是我自己」。
int64_t NeoGetLocalPlayerUniqueId(void) {
    std::lock_guard<std::mutex> lk(g_neoMutex);
    return g_local.entity_unique_id;
}

void NeoSetLocalPlayerHealth(double health, int32_t air) {
    std::lock_guard<std::mutex> lk(g_neoMutex);
    if (health >= 0) g_local.health = health;
    if (air >= 0)    g_local.air = air;
    g_local.valid = true;
}

void NeoSetLocalPlayerGameMode(int32_t game_mode) {
    std::lock_guard<std::mutex> lk(g_neoMutex);
    g_local.game_mode = game_mode;
    // creative 位随游戏模式同步（1 = creative）
    if (game_mode == 1) g_local.flags |= LF_CREATIVE;
    else                g_local.flags &= ~(uint32_t)LF_CREATIVE;
    g_local.valid = true;
}

void NeoSetLocalPlayerClientVersion(int32_t version) {
    std::lock_guard<std::mutex> lk(g_neoMutex);
    g_local.client_version = version;
}

void NeoSetLocalPlayerFlags(uint32_t flags) {
    std::lock_guard<std::mutex> lk(g_neoMutex);
    g_local.flags = flags;
    if (g_local.game_mode == 1) g_local.flags |= LF_CREATIVE;
    g_local.valid = true;
}

// 只动这一位（读改写），不整体替换 flags —— 整体替换会把 LF_CREATIVE 等其它位抹掉。
void NeoSetLocalPlayerOnGround(uint8_t on_ground) {
    std::lock_guard<std::mutex> lk(g_neoMutex);
    if (on_ground) g_local.flags |=  LF_ON_GROUND;
    else           g_local.flags &= ~(uint32_t)LF_ON_GROUND;
    g_local.valid = true;
}

// ⚠ 只处理**本地玩家**自己那条（entity_unique_id 必须非 0 且与本地玩家一致）：
void NeoSetLocalPlayerAbilityFlags(int64_t entity_unique_id, uint32_t abilities) {
    std::lock_guard<std::mutex> lk(g_neoMutex);
    if (entity_unique_id == 0) return;
    if (g_local.entity_unique_id == 0) return;      // 本地 ID 尚未登记 -> 无法判定，跳过
    if (entity_unique_id != g_local.entity_unique_id) return;

    // ⚠ 这里**不包含 AB_OPERATOR**。OP 的权威来源是 CommandPermissions（见
    // set_local_operator_locked），而 CallbackManager::onUpdateAbilities 的调用顺序是
    const uint32_t mask = (1u << AB_INVULNERABLE) | (1u << AB_FLYING) | (1u << AB_MAY_FLY);
    g_local.flags &= ~mask;
    if (abilities & (1u << AB_INVULNERABLE)) g_local.flags |= LF_INVULNERABLE;
    if (abilities & (1u << AB_FLYING))       g_local.flags |= LF_FLYING;
    if (abilities & (1u << AB_MAY_FLY))      g_local.flags |= LF_MAY_FLY;
    g_local.valid = true;
}

// 本地玩家 OP 位的独立写入口。
// 内部实现：**不取锁**，调用方必须已持 g_neoMutex。
static void set_local_operator_locked(int64_t entity_unique_id, uint8_t is_op) {
    if (entity_unique_id == 0) return;
    if (g_local.entity_unique_id == 0) return;
    if (entity_unique_id != g_local.entity_unique_id) return;
    if (is_op) g_local.flags |=  LF_OPERATOR;
    else       g_local.flags &= ~(uint32_t)LF_OPERATOR;
    g_local.flags |= LF_OPERATOR_SEEN;
    g_local.valid = true;
}

// 对外入口（自己取锁）。
void NeoSetLocalPlayerOperator(int64_t entity_unique_id, uint8_t is_op) {
    std::lock_guard<std::mutex> lk(g_neoMutex);
    set_local_operator_locked(entity_unique_id, is_op);
}

void NeoUpsertPlayer(const char* name, const char* uuid, const char* xuid,
                     const char* platform_chat_id, const char* skin_id,
                     int64_t entity_unique_id, int32_t build_platform,
                     uint8_t is_op, uint8_t host, uint8_t sub_client) {
    if (!uuid || !*uuid) return;
    std::lock_guard<std::mutex> lk(g_neoMutex);

    PlayerRec& r = g_playersByUuid[uuid];
    // 记下旧值：下面要改写「name / entity_unique_id」这两列，而它们各有一条反向
    // 索引（g_uuidByName / g_uuidByEntityUid）。不擦旧条目就会留下「旧名字仍能
    // 查到该玩家」「旧实体 id 仍解析到该玩家」的幽灵索引，且永不被回收。
    const std::string prevName = r.name;
    const int64_t    prevEuid = r.entity_unique_id;
    if (name)             r.name             = name;
    if (xuid)             r.xuid             = xuid;
    if (platform_chat_id) r.platform_chat_id = platform_chat_id;
    if (skin_id)          r.skin_id          = skin_id;
    r.uuid             = uuid;
    r.entity_unique_id = entity_unique_id;
    r.build_platform   = build_platform;
    r.is_op            = (is_op != 0);
    r.host             = (host != 0);
    r.sub_client       = (sub_client != 0);
    r.online           = true;
    if (r.login_time == 0) {
        r.login_time = (int64_t)std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
    }
    if (!r.name.empty()) {
        if (!prevName.empty() && prevName != r.name) {
            auto old = g_uuidByName.find(prevName);
            if (old != g_uuidByName.end() && old->second == r.uuid) g_uuidByName.erase(old);
        }
        g_uuidByName[r.name] = r.uuid;
    }
    if (entity_unique_id != 0) {
        if (prevEuid != 0 && prevEuid != entity_unique_id) {
            auto old = g_uuidByEntityUid.find(prevEuid);
            if (old != g_uuidByEntityUid.end() && old->second == r.uuid) g_uuidByEntityUid.erase(old);
        }
        g_uuidByEntityUid[entity_unique_id] = r.uuid;
    }
}

// 设备 ID 只在 AddPlayer(12) 里出现，而该包与 PlayerList(63) 的到达顺序不固定，
// 故单独提供 setter，而不是往 NeoUpsertPlayer 的签名尾部再加一个参数
//（那会迫使两个既有调用点都改，且让「谁负责填哪一列」变得含混）。
void NeoSetPlayerDeviceID(const char* uuid, const char* device_id) {
    if (!uuid || !*uuid) return;
    std::lock_guard<std::mutex> lk(g_neoMutex);
    PlayerRec* r = findPlayerLocked(uuid);
    if (!r) return;
    if (device_id) r->device_id = device_id;
}

// OnPlayerDie（PyRpc / ModEventS2C）→ 玩家存活状态。
// 原 前置_玩家死亡检测 在 Python 层监听 PyRpc 并自行解 msgpack；这里由收包线程
// 直接落表，插件不再需要自行解包/反查玩家对象。
// 返回玩家名（malloc 副本，调用方 free）；实体表里查不到对应玩家时返回 nullptr，
// 但仍会更新实体表的 alive 位（GetEntityLif 等读的就是这一份）。
char* NeoApplyPlayerDie(int64_t entity_unique_id, uint8_t died) {
    if (entity_unique_id == 0) return nullptr;
    std::lock_guard<std::mutex> lk(g_neoMutex);
    const bool alive = (died == 0);
    std::string name;
    auto uit = g_uuidByEntityUid.find(entity_unique_id);
    if (uit != g_uuidByEntityUid.end()) {
        auto pit = g_playersByUuid.find(uit->second);
        if (pit != g_playersByUuid.end()) {
            pit->second.alive = alive;
            name = pit->second.name;
        }
    }
    auto eit = g_entities.find(entity_unique_id);
    if (eit != g_entities.end()) eit->second.alive = alive;
    if (name.empty()) return nullptr;
    return strdup_alloc(name);
}

// 存活状态：1 = 存活 / 0 = 死亡 / -1 = 未知（未登记该实体）
int32_t NeoGetPlayerAliveState(int64_t entity_unique_id) {
    if (entity_unique_id == 0) return -1;
    std::lock_guard<std::mutex> lk(g_neoMutex);
    auto uit = g_uuidByEntityUid.find(entity_unique_id);
    if (uit != g_uuidByEntityUid.end()) {
        auto pit = g_playersByUuid.find(uit->second);
        if (pit != g_playersByUuid.end()) return pit->second.alive ? 1 : 0;
    }
    auto eit = g_entities.find(entity_unique_id);
    if (eit != g_entities.end()) return eit->second.alive ? 1 : 0;
    return -1;
}

// ItemStackResponse(148) 到达（由 CallbackManager 在收包线程调用）。
// 有事务在等 ⇒ 把整个包的响应交给它并唤醒；没有 ⇒ 直接丢弃
//（neomega 的 currentItemStackResponseListener == nil 时同样 return，即"没人等就丢掉"）。
void NeoOnItemStackResponsePacket(const uint8_t* body, int32_t len) {
    if (!body || len <= 0) return;

    // ★ 没人等就一个字节都不解析 ★
    // 事务在 WritePacket **之前** 就挂上了，所以「应答到达时已有事务」恒成立；
    // 这里先看一眼能省掉每包一次堆分配 + 全量反序列化（服务端每 tick 都可能推
    // 与我们无关的 148 包，比如别的窗口操作）。
    {
        std::lock_guard<std::mutex> lk(g_neoMutex);
        if (!g_itemStackTxn || g_itemStackTxn->done) return;
    }

    ItemStackResponse resp;
    // 零拷贝解析：body 在本次调用期间有效，直接喂指针，不再整包拷一份。
    resp.Deserializ(body, static_cast<size_t>(len));

    bool allDone = false;
    {
        std::lock_guard<std::mutex> lk(g_neoMutex);
        std::shared_ptr<ItemStackTxn> txn = g_itemStackTxn;
        if (!txn || txn->done) return;
        // 服务端会把一次 ItemStackRequest 的多条应答**拆成多个 148 包**送达
        // 必须**追加**：覆盖式赋值会让先到的包把后面的全冲掉，等待方永远只看得到 1 条。
        for (size_t i = 0; i < resp.Responses.size(); i++) {
            const int32_t rid = resp.Responses[i].RequestID;
            // ★ 只收本次事务认领的应答 ★
            // 上一次超时事务的应答可能迟到（服务端仍在处理），不过滤就会混进新事务，
            // 让 responses 越积越多、还会干扰按 RequestID 的匹配。
            // RequestID = -1 是本服偶发的「不带 id」应答，批量路径要靠目标槽兜底
            // 匹配（见 NeoItemStackTransferBatch），必须保留。
            bool want = (rid == -1);
            if (!want) {
                for (size_t k = 0; k < txn->needIds.size(); k++) {
                    if (txn->needIds[k] == rid) { want = true; break; }
                }
            }
            if (!want) continue;
            txn->responses.push_back(resp.Responses[i]);
            LOG(LOG_VERBOSE, "[itemstack] resp reqID=", (int)rid,
                " status=", (int)resp.Responses[i].Status,
                " containers=", (int)resp.Responses[i].Containers.size(),
                " total=", (int)txn->responses.size());
        }
        // 重算「已凑齐几个 needId」：needId 数量 ≤ 27，重算是 O(n²) 但 n 极小，
        // 换来等待方谓词可以 O(1) 判断（原来每个通知都要在锁内扫一遍二维）。
        size_t hit = 0;
        for (size_t k = 0; k < txn->needIds.size(); k++) {
            for (size_t j = 0; j < txn->responses.size(); j++) {
                if (txn->responses[j].RequestID == txn->needIds[k]) { hit++; break; }
            }
        }
        txn->matched = hit;
        allDone = (hit >= txn->needIds.size());
        if (allDone) txn->done = true;
    }
    // 部分到达也要唤醒（谓词会继续等剩下的），凑齐则让等待方立刻返回。
    (void)allDone;
    g_itemStackCv.notify_all();
}

void NeoRemovePlayer(const char* uuid) {
    if (!uuid) return;
    std::lock_guard<std::mutex> lk(g_neoMutex);
    std::string u = resolveUuidLocked(uuid);
    if (u.empty()) return;
    auto it = g_playersByUuid.find(u);
    if (it == g_playersByUuid.end()) return;
    g_uuidByName.erase(it->second.name);
    g_uuidByEntityUid.erase(it->second.entity_unique_id);
    // 绑定计数也要跟着清：它设计上「与会话同生共死」，但单个玩家离场
    // 只走本函数（不会触发 NeoClearPlayerAndEntityState）。不清的话，改名的玩家
    // 再次进服时计数非 0，插件会跳过绑定。
    g_playerUsingCount.erase(u);
    g_playersByUuid.erase(it);
}

void NeoSetPlayerOnline(const char* uuid, uint8_t online) {
    if (!uuid) return;
    std::lock_guard<std::mutex> lk(g_neoMutex);
    PlayerRec* r = findPlayerLocked(uuid);
    if (r) r->online = (online != 0);
}

void NeoSetPlayerAbilities(const char* uuid, uint32_t abilities,
                           uint32_t player_permissions, uint32_t command_permissions) {
    if (!uuid) return;
    std::lock_guard<std::mutex> lk(g_neoMutex);
    PlayerRec* r = findPlayerLocked(uuid);
    if (!r) return;
    r->abilities           = abilities;
    r->player_permissions  = player_permissions;
    r->command_permissions = command_permissions;
    r->is_op = (command_permissions > 0);
    // 本地玩家同步 OP 位。必须用 _locked 版：本函数已持 g_neoMutex。
    set_local_operator_locked(r->entity_unique_id, r->is_op ? 1 : 0);
}

void NeoSetPlayerAbilitiesByEntity(int64_t entity_unique_id, uint32_t abilities,
                                   uint32_t player_permissions, uint32_t command_permissions) {
    if (entity_unique_id == 0) return;
    std::lock_guard<std::mutex> lk(g_neoMutex);
    auto it = g_uuidByEntityUid.find(entity_unique_id);
    if (it == g_uuidByEntityUid.end()) return;
    PlayerRec* r = findPlayerByUuidLocked(it->second);
    if (!r) return;
    r->abilities           = abilities;
    r->player_permissions  = player_permissions;
    r->command_permissions = command_permissions;
    r->is_op = (command_permissions > 0);
    // 本地玩家同步 OP 位。必须用 _locked 版：本函数已持 g_neoMutex。
    set_local_operator_locked(r->entity_unique_id, r->is_op ? 1 : 0);
}

void NeoUpsertEntity(int64_t entity_unique_id, int64_t runtime_id, const char* type,                     double x, double y, double z, double yaw, double pitch) {
    if (entity_unique_id == 0) return;
    std::lock_guard<std::mutex> lk(g_neoMutex);
    EntityRec* rec = findOrCreateEntityLocked(entity_unique_id);
    if (!rec) return;
    EntityRec& e = *rec;
    stamp_entity_spawn_locked(e);   // 首次登记才打点（重复 upsert 不刷新）
    e.unique_id = entity_unique_id;
    bind_runtime_id_locked(e, runtime_id);
    if (type) e.type = type;
    e.x = x; e.y = y; e.z = z; e.yaw = yaw; e.pitch = pitch;
    e.alive = true;
    if (e.runtime_id != 0) g_entityUidByRuntimeId[e.runtime_id] = entity_unique_id;
}

// spawn 场景专用：**仅当实体尚不存在时**才建表（坐标给 0 占位），
void NeoEnsureEntity(int64_t entity_unique_id, int64_t runtime_id, const char* type) {
    if (entity_unique_id == 0) return;
    std::lock_guard<std::mutex> lk(g_neoMutex);
    EntityRec* rec = findOrCreateEntityLocked(entity_unique_id);
    if (!rec) return;
    EntityRec& e = *rec;
    stamp_entity_spawn_locked(e);      // 仅首次建表打点，与 NeoUpsertEntity 同口径
    e.unique_id = entity_unique_id;
    bind_runtime_id_locked(e, runtime_id);
    if (type) e.type = type;
    e.alive = true;
    if (e.runtime_id != 0) g_entityUidByRuntimeId[e.runtime_id] = entity_unique_id;
}

void NeoSetEntityPos(int64_t entity_unique_id, double x, double y, double z,
                     double yaw, double pitch) {
    if (entity_unique_id == 0) return;
    std::lock_guard<std::mutex> lk(g_neoMutex);
    EntityRec* rec = findOrCreateEntityLocked(entity_unique_id);
    if (!rec) return;
    EntityRec& e = *rec;
    stamp_entity_spawn_locked(e);
    e.unique_id = entity_unique_id;
    e.x = x; e.y = y; e.z = z;
    e.yaw = yaw; e.pitch = pitch;
    e.alive = true;
}

void NeoSetEntityPosByRuntimeId(int64_t runtime_id, double x, double y, double z,
                                double yaw, double pitch) {
    if (runtime_id == 0) return;
    std::lock_guard<std::mutex> lk(g_neoMutex);
    auto it = g_entityUidByRuntimeId.find(runtime_id);
    if (it == g_entityUidByRuntimeId.end()) return;   // 尚未由 AddPlayer 建立关联
    EntityRec* rec = findOrCreateEntityLocked(it->second);
    if (!rec) return;                                 // 表已满（记录被截断后不应发生，兜住即可）
    EntityRec& e = *rec;
    stamp_entity_spawn_locked(e);
    e.unique_id = it->second;
    e.runtime_id = runtime_id;
    e.x = x; e.y = y; e.z = z;
    e.yaw = yaw; e.pitch = pitch;
    e.alive = true;
}

void NeoSetEntityHealth(int64_t entity_unique_id, double hp) {
    if (entity_unique_id == 0) return;
    std::lock_guard<std::mutex> lk(g_neoMutex);
    EntityRec* rec = findOrCreateEntityLocked(entity_unique_id);
    if (!rec) return;
    EntityRec& e = *rec;
    stamp_entity_spawn_locked(e);
    e.unique_id = entity_unique_id;
    e.hp = hp;
    e.alive = (hp > 0);
}

void NeoRemoveEntity(int64_t entity_unique_id) {
    std::lock_guard<std::mutex> lk(g_neoMutex);
    auto it = g_entities.find(entity_unique_id);
    if (it == g_entities.end()) return;
    // ⚠ 必须先校验这个 runtime_id 当前是不是还指向本实体。
    auto m = g_entityUidByRuntimeId.find(it->second.runtime_id);
    if (m != g_entityUidByRuntimeId.end() && m->second == entity_unique_id) {
        g_entityUidByRuntimeId.erase(m);
    }
    g_entities.erase(it);
}

// 断线 / 换服重连时清空玩家与实体登记表。
// （完整说明见 _comment_backup 同名文件）
void NeoClearPlayerAndEntityState(void) {
    std::lock_guard<std::mutex> lk(g_neoMutex);
    g_playersByUuid.clear();
    g_uuidByName.clear();
    g_uuidByEntityUid.clear();
    g_entities.clear();
    g_entityUidByRuntimeId.clear();
    // 绑定计数同样是会话级的：不在这里清，换服后同 uuid 再进来会被插件误判为「已绑定」。
    g_playerUsingCount.clear();

    // 下面四张表同样是会话级的，原来没清。漏清的后果都是「上一局的数据渲染到新一局」：
    g_cmdGuidWatch.clear();
    g_cmdGuidResp.clear();
    g_chatQueue.clear();
    g_cmdRespQueue.clear();
    // 事务也要拆：断线时可能还有线程卡在 run_item_stack_txn 的 wait_for 上，
    // 直接 reset 会让它白等到超时。置 done + reset + 唤醒，等的人立刻退出。
    if (g_itemStackTxn) {
        g_itemStackTxn->done = true;
        g_itemStackTxn.reset();
        g_itemStackCv.notify_all();
    }
    g_cmdGuidWatchActive.store(false, std::memory_order_relaxed);
}

//  实体元数据查询（SetActorData(39) -> ActorDataStore）
// 这里的 runtime_id 与 g_entities 的 runtime_id 同源（AddPlayer / AddActor 写入），
// 但元数据缓存独立存放：本包是增量下发，必须按键累计，不能当成一次性快照。
int NeoHasActorData(int64_t runtime_id) {
    if (runtime_id <= 0) return 0;
    // 只判存在。原来用 TryGet（拷整份元数据表，玩家类实体 30～60 个键
    // ⇒ 30～60 次节点 malloc），而这里根本不需要内容。
    return ActorDataStore::Has(static_cast<uint64_t>(runtime_id)) ? 1 : 0;
}

int NeoGetActorDataFlag(int64_t runtime_id, uint32_t key, uint32_t bit) {
    if (runtime_id <= 0) return 0;
    return ActorDataStore::GetFlag(static_cast<uint64_t>(runtime_id), key, bit) ? 1 : 0;
}

double NeoGetActorDataNumber(int64_t runtime_id, uint32_t key) {
    if (runtime_id <= 0) return 0.0;
    // 单键取值：只拷那一项（原来是整表拷贝再 Find）。
    ActorDataValue value;
    if (!ActorDataStore::GetValueCopy(static_cast<uint64_t>(runtime_id), key, value)) return 0.0;
    const ActorDataValue* v = &value;
    // Float32 走 f，其余整型走 i；CompoundTag / Vec3 / BlockPos 不是标量，不在这里返回。
    if (v->type == EntityDataTypeFloat32) return static_cast<double>(v->f);
    if (v->type == EntityDataTypeCompoundTag || v->type == EntityDataTypeVec3 ||
        v->type == EntityDataTypeBlockPos) return 0.0;
    return static_cast<double>(v->i);
}

char* NeoGetActorDataString(int64_t runtime_id, uint32_t key) {
    if (runtime_id <= 0) return nullptr;
    // 同上：单键取值。
    ActorDataValue value;
    if (!ActorDataStore::GetValueCopy(static_cast<uint64_t>(runtime_id), key, value)) return nullptr;
    const ActorDataValue* v = &value;

    std::string text;
    if (v->type == EntityDataTypeString) {
        text = v->s;
    } else if (v->type == EntityDataTypeCompoundTag) {
        // 复合标签没有「字符串值」：给出 Json 紧凑串，避免调用方拿到空串还以为成功。
        Json::StreamWriterBuilder wb;
        wb["indentation"] = "";
        text = Json::writeString(wb, v->nbt);
    } else {
        return nullptr;                       // 标量键不按字符串返回（用 Number/Flag）
    }

    char* out = static_cast<char*>(std::malloc(text.size() + 1));
    if (!out) return nullptr;
    std::memcpy(out, text.c_str(), text.size() + 1);
    return out;
}

void NeoPushChatTyped(const char* player, const char* msg, uint8_t textType) {
    // 两条分支随拉式队列一起下线 —— 它们的唯一出口是 g_omegaEvents，已删除。
    // textType 保留在签名里以兼容既有调用点，但不再参与分流。
    (void)textType;
    const std::string who = player ? player : "";
    std::string payload = fmt("{\"player\":%s,\"msg\":%s}",
                              jstr(who).c_str(),
                              jstr(msg ? msg : "").c_str());
    std::lock_guard<std::mutex> lk(g_neoMutex);
    // 旧查询队列（prism.wait_msg 依赖它）；仅当显式 listen_chat 时入队。
    // 注意：push_bounded 形参是转发引用，必须给右值 —— 传左值会推成 std::string&
    // 而与 `std::deque<T>&` 失配（C2672）。
    if (g_listenChat) push_bounded(g_chatQueue, std::string(payload));
    g_chatCv.notify_all();   // 唤醒 prism.wait_msg 的等待循环
}

void NeoPushChat(const char* player, const char* msg) {
    NeoPushChatTyped(player, msg, kTextTypeChat);
}

void NeoPushCommandOutput(const char* retrieverID, uint32_t success_count,
                          const char* messages_json) {
    // 现在同时用于 engine.command_wait 的按 guid 分流。
    std::string payload = fmt("{\"SuccessCount\":%u,\"messages\":%s}",
                              success_count,
                              (messages_json && *messages_json) ? messages_json : "[]");
    std::lock_guard<std::mutex> lk(g_neoMutex);
    // 只有存在按 guid 等待者时才走分流；否则这里只是一次 relaxed load。
    if (g_cmdGuidWatchActive.load(std::memory_order_relaxed)) {
        const std::string key = normalize_uuid(retrieverID);
        auto it = key.empty() ? g_cmdGuidWatch.end() : g_cmdGuidWatch.find(key);
        if (it != g_cmdGuidWatch.end()) {
            g_cmdGuidWatch.erase(it);
            if (g_cmdGuidResp.size() >= 64) g_cmdGuidResp.erase(g_cmdGuidResp.begin());
            g_cmdGuidResp[key] = payload;   // 拷贝：下面 payload 还要 move 进全局队列
            g_cmdGuidWatchActive.store(!g_cmdGuidWatch.empty(), std::memory_order_relaxed);
            g_cmdGuidCv.notify_all();
        }
    }
    push_bounded(g_cmdRespQueue, std::move(payload));
    // 唤醒等待方。锁内 notify 合法：等待方在自己的谓词检查失败后才真正阻塞，
    // 且入队发生在本锁内，不存在「notify 早于 wait」的丢失唤醒。
    g_cmdRespCv.notify_all();
}

// 已下线的 EV_PLAYER_CHANGE 事件；逐条玩家进出改由 CallbackManager 的
// engine.trigger("on_player_list") 统一推送。

// 这 8 个函数（NeoOmegaPushChat / PlayerChange / CommandResponse / SoftCallResp /
// SoftListen / SoftApiCall / McPacket / McBytesPacket）只写已删除的 g_omegaEvents，
// 且全库零调用点 —— 删除后事件统一由 engine.trigger 推送（CallbackManager 内）。

void NeoSetSetting(const char* key, const char* value) {
    if (!key || !*key) return;
    std::lock_guard<std::mutex> lk(g_neoMutex);
    g_settings[key] = value ? value : "";
}

void NeoSetBotBasicInfo(const char* json) {
    std::lock_guard<std::mutex> lk(g_neoMutex);
    g_botBasicInfo = json ? json : "";
}

void NeoSetBotExtendInfo(const char* json) {
    std::lock_guard<std::mutex> lk(g_neoMutex);
    g_botExtendInfo = json ? json : "";
}

void NeoSetPacketNameIdMapping(const char* json) {
    std::lock_guard<std::mutex> lk(g_neoMutex);
    g_packetNameIdMapping = json ? json : "";
}

void NeoUuid36FromBytes(const uint8_t* bytes16, char* out37) {
    if (!out37) return;
    if (!bytes16) { out37[0] = '\0'; return; }
    std::string s = uuid36(bytes16, 16);
    memcpy(out37, s.c_str(), s.size() + 1);
}

void NeoUpperHex16(const uint8_t* bytes16, char* out33) {
    if (!out33) return;
    if (!bytes16) { out33[0] = '\0'; return; }
    std::string s = upper_hex(bytes16, 16);
    memcpy(out33, s.c_str(), s.size() + 1);
}

} // extern "C"（写入 API 段）

//  C++ 内部 helper（不在 extern "C" 里：返回 std::string / Json::Value
//  等 C++ 类型，进了 extern "C" 会触发 C4190「已指定 C 链接但返回
//  与 C 不兼容的类型」。下方 extern "C" 块内的 API 可以正常调用它们。

// ASCII 空白裁剪（对应 neomega 的 strings.TrimSpace）。不直接用 std::isspace：
// 后者受 locale 影响，对 UTF-8 多字节会逐字节误判。
static std::string trim_ascii_space(const std::string& s) {
    static const char kWs[] = " \t\r\n\v\f";
    const size_t b = s.find_first_not_of(kWs);
    if (b == std::string::npos) return std::string();
    const size_t e = s.find_last_not_of(kWs);
    return s.substr(b, e - b + 1);
}

// nbt::Tag -> Json::Value（保留原始类型：数字是数字、字符串是字符串）。
// 深度单独设上限：tag 来自服务端，nbt::Parse 虽已有 maxDepth，但这里是第二条递归路径，
// 自己也要有界，不能依赖上游。
static Json::Value nbt_tag_to_json(const nbt::Tag& t, int depth)
{
    constexpr int kMaxDepth = 32;
    if (depth > kMaxDepth) return Json::Value();

    switch (t.type()) {
    case nbt::Type::Byte:   return Json::Value(static_cast<Json::Int>(*t.getIf<int8_t>()));
    case nbt::Type::Short:  return Json::Value(static_cast<Json::Int>(*t.getIf<int16_t>()));
    case nbt::Type::Int:    return Json::Value(static_cast<Json::Int>(*t.getIf<int32_t>()));
    case nbt::Type::Int64:  return Json::Value(static_cast<Json::Int64>(*t.getIf<int64_t>()));
    case nbt::Type::Float:  return Json::Value(static_cast<double>(*t.getIf<float>()));
    case nbt::Type::Double: return Json::Value(*t.getIf<double>());
    case nbt::Type::String: return Json::Value(*t.getIf<std::string>());
    case nbt::Type::End:    return Json::Value();
    case nbt::Type::Compound: {
        Json::Value o(Json::objectValue);
        if (const auto* c = t.getIf<nbt::Tag::Compound>()) {
            for (const auto& kv : *c) o[kv.first] = nbt_tag_to_json(kv.second, depth + 1);
        }
        return o;
    }
    case nbt::Type::List: {
        Json::Value a(Json::arrayValue);
        if (const auto* l = t.getIf<nbt::Tag::List>()) {
            for (const auto& e : *l) a.append(nbt_tag_to_json(e, depth + 1));
        }
        return a;
    }
    case nbt::Type::ByteArray: {
        Json::Value a(Json::arrayValue);
        if (const auto* v = t.getIf<nbt::Tag::ByteArray>()) {
            for (int8_t e : *v) a.append(static_cast<Json::Int>(e));
        }
        return a;
    }
    case nbt::Type::IntArray: {
        Json::Value a(Json::arrayValue);
        if (const auto* v = t.getIf<nbt::Tag::IntArray>()) {
            for (int32_t e : *v) a.append(static_cast<Json::Int>(e));
        }
        return a;
    }
    case nbt::Type::LongArray: {
        Json::Value a(Json::arrayValue);
        if (const auto* v = t.getIf<nbt::Tag::LongArray>()) {
            for (int64_t e : *v) a.append(static_cast<Json::Int64>(e));
        }
        return a;
    }
    }
    return Json::Value();
}

static std::string json_to_compact_string(const Json::Value& v)
{
    Json::StreamWriterBuilder b;
    b["indentation"] = "";   // 单行：便于日志打印与 Python json.loads
    return Json::writeString(b, v);
}

// 从「方块实体 NBT 的 JSON」里取字段（宽进：bool / number / 字符串数字都接受）
static int64_t nbt_json_int(const Json::Value& obj, const char* key, int64_t def)
{
    const Json::Value& v = obj[key];
    if (v.isNull()) return def;
    if (v.isBool()) return v.asBool() ? 1 : 0;
    if (v.isIntegral() || v.isInt64() || v.isUInt64()) return v.asInt64();
    if (v.isDouble()) return static_cast<int64_t>(v.asDouble());
    return def;
}

static std::string nbt_json_str(const Json::Value& obj, const char* key, const std::string& def)
{
    const Json::Value& v = obj[key];
    return v.isString() ? v.asString() : def;
}

static bool nbt_json_bool(const Json::Value& obj, const char* key, bool def)
{
    const Json::Value& v = obj[key];
    if (v.isNull()) return def;
    if (v.isBool()) return v.asBool();
    return nbt_json_int(obj, key, def ? 1 : 0) != 0;
}

// 以当前本地状态构造 neomega 口径的机器人基础信息 JSON（调用方需持 g_neoMutex）。
// BotName 是 neomega 的字段名（见 ToolDelta neo_conn.py ClientMaintainedBotBasicInfo）。
// 放这里而不是 extern "C" 段内：返回 std::string 会触发 C4190。
static std::string build_bot_basic_info_locked() {
    return fmt(
        "{\"BotName\":%s,\"BotUUID\":\"\",\"BotRuntimeID\":%lld,\"BotUniqueID\":%lld,"
        "\"BotDimension\":%d,\"BotPosition\":{\"x\":%s,\"y\":%s,\"z\":%s},"
        "\"BotGameMode\":%d,\"BotPermissionLevel\":0}",
        jstr(g_local.name).c_str(),
        (long long)g_local.entity_runtime_id, (long long)g_local.entity_unique_id,
        g_local.dimension,
        jnum(g_local.x).c_str(), jnum(eye_to_feet(g_local.y)).c_str(), jnum(g_local.z).c_str(),
        g_local.game_mode);
}

//  告示牌语义层辅助（C++ 内部实现）
//  这两个函数必须在 extern "C" 段之外：sign_text_compound 返回
//  Json::Value（C++ 类型），放进 extern "C" 会触发 C4190。
static bool parse_sign_lines(const char* src, std::vector<std::string>& out, std::string& err)
{
    out.clear();
    (void)err;
    if (!src) return true;
    const std::string s(src);
    if (s.empty()) return true;

    // JSON 数组形态：首字符是 '[' 才尝试；解析失败就退回按换行切
    // （"[公告] 第一行" 这类普通文本不该被当成坏 JSON 报错）。
    size_t first = s.find_first_not_of(" \t\r\n");
    if (first != std::string::npos && s[first] == '[') {
        Json::Value arr;
        Json::CharReaderBuilder b;
        b["collectComments"] = false;
        std::string errs;
        std::string body = s.substr(first);
        std::unique_ptr<Json::CharReader> r(b.newCharReader());
        if (r->parse(body.data(), body.data() + body.size(), &arr, &errs) && arr.isArray()) {
            for (Json::ArrayIndex i = 0; i < arr.size(); ++i) {
                if (arr[i].isString())        out.push_back(arr[i].asString());
                else if (arr[i].isIntegral()) out.push_back(std::to_string(arr[i].asInt64()));
                else                          out.push_back(std::string());
            }
            return true;
        }
    }

    size_t start = 0;
    while (true) {
        size_t nl = s.find('\n', start);
        if (nl == std::string::npos) { out.push_back(s.substr(start)); break; }
        out.push_back(s.substr(start, nl - start));
        start = nl + 1;
    }
    return true;
}

static Json::Value sign_text_compound(const std::vector<std::string>& lines,
                                      int32_t color_argb, bool glowing)
{
    // 四行用 '\n' 连成一个字符串是 Bedrock 的硬规定：FrontText.Text 里
    // 行分隔只有一个字节空间，多给一行会被截断成前三行 + 残字。
    std::string joined;
    for (size_t i = 0; i < 4; ++i) {
        if (i) joined.push_back('\n');
        if (i < lines.size()) joined += lines[i];
    }

    const int32_t argb = (color_argb == -1) ? static_cast<int32_t>(0xFF000000u) : color_argb;

    // 显式类型标注：告示牌这几个字段协议上是 TAG_Byte，靠 JSON 形态推断
    // 会得到 TAG_Int（小整数），客户端按 Byte 读 → 整包不认，牌子空白。
    auto typed_byte = [](int v) {
        Json::Value o(Json::objectValue);
        o["__t"] = "byte";
        o["v"]   = v;
        return o;
    };

    Json::Value t(Json::objectValue);
    t["Text"]              = joined;
    // ★ 网易服走聊天过滤 ★ 服务端下发的 Sign NBT 带 FilteredText / TextOwner，
    // 我们只给 Text 时它判定「这段文字没过审」→ 回写一份把 Text 清空的 56 包，
    // 表现就是牌子永远空白（实抓 tx 12 条带中文、rx 0 条带中文）。
    // 三项按服务端自己的字段集补齐，FilteredText 与 Text 同值即视为已过审。
    t["FilteredText"]      = joined;
    t["TextOwner"]         = "";
    t["SignTextColor"]     = static_cast<Json::Int>(argb);   // TAG_Int，值已是 int32
    t["PersistFormatting"] = typed_byte(1);
    t["IgnoreLighting"]    = typed_byte(glowing ? 1 : 0);
    t["HideGlowOutline"]   = typed_byte(glowing ? 0 : 1);
    t["IgnoreLegacyBug"]   = typed_byte(0);
    return t;
}

//  C API 实现

extern "C" {

//  Core / Event：neomega 拉式事件模型（main.go 语义）

// 对外声明 API 版本。>=100 时 ToolDelta 走 msgpack 消费路径，
// >=115 才允许 SetPacketFilterMode —— Vector 两者都已具备。
int32_t OmegaAPIVersion(void) {
    return 115;
}

//  omega「连接与生命周期」函数族下线；Vector 自带连接，不存在需拉起的外部接入点。）

// 取事件并置为「当前事件」。返回 {EventType, RetrieverID}，两者都需 FreeMem。
// 在移除 omega 连接状态后**必须**改写成「等 200ms 仍空就返回空事件」——

// 命令响应消费（prism.sendcmd_with_resp / is_cmd_success 依赖它）。
// 现在只从查询队列取数（唯一数据源）。
char* ConsumeCommandResponseCB(void) {
    std::lock_guard<std::mutex> lk(g_neoMutex);
    if (g_cmdRespQueue.empty()) return nullptr;
    std::string s = std::move(g_cmdRespQueue.front());
    g_cmdRespQueue.pop_front();
    return strdup_alloc(s);
}

// 「已有可消费的命令响应」——必须与 ConsumeCommandResponseCB 的取数条件一致，
// 否则等待方可能被唤醒后仍取不到数据，退化成忙等。
static bool have_cmd_response_locked() {
    return !g_cmdRespQueue.empty();
}

// 阻塞等待命令响应到达（最多 timeout_ms 毫秒）。
// 用条件变量替代固定步进轮询：响应到达即刻唤醒（最坏额外延迟 ≈ 0），无响应期间
// 完全不唤醒。调用方须在已释放 GIL 的状态下调用（内部会阻塞）。
void NeoWaitCommandResponse(int timeout_ms) {
    if (timeout_ms <= 0) return;
    std::unique_lock<std::mutex> lk(g_neoMutex);
    if (have_cmd_response_locked()) return;   // 已可消费，不必再等
    // 必须带谓词：wait_for 允许在没有 notify 的情况下虚假唤醒（spurious wakeup）。
    // 不带谓词时一次虚假唤醒就直接返回，上层拿不到响应又回来等 ——
    // prism 的 wait_cmd 就退化成了忙轮询。
    g_cmdRespCv.wait_for(lk, std::chrono::milliseconds(timeout_ms),
                         [&] { return have_cmd_response_locked(); });
}

// ---- 按 guid 取命令响应（engine.command_wait / command_exec）----

void NeoWatchCommandGuid(const char* guid) {
    if (!guid || !*guid) return;
    const std::string key = normalize_uuid(guid);
    if (key.empty()) return;
    std::lock_guard<std::mutex> lk(g_neoMutex);
    g_cmdGuidWatch.insert(key);
    g_cmdGuidWatchActive.store(true, std::memory_order_relaxed);
}

void NeoUnwatchCommandGuid(const char* guid) {
    if (!guid || !*guid) return;
    const std::string key = normalize_uuid(guid);
    std::lock_guard<std::mutex> lk(g_neoMutex);
    g_cmdGuidWatch.erase(key);
    g_cmdGuidResp.erase(key);
    g_cmdGuidWatchActive.store(!g_cmdGuidWatch.empty(), std::memory_order_relaxed);
}

char* NeoTakeCommandResponseByGuid(const char* guid) {
    if (!guid || !*guid) return nullptr;
    const std::string key = normalize_uuid(guid);
    std::lock_guard<std::mutex> lk(g_neoMutex);
    auto it = g_cmdGuidResp.find(key);
    if (it == g_cmdGuidResp.end()) return nullptr;
    std::string s = std::move(it->second);
    g_cmdGuidResp.erase(it);
    return strdup_alloc(s);
}

void NeoWaitCommandResponseByGuid(const char* guid, int timeout_ms) {
    if (!guid || !*guid || timeout_ms <= 0) return;
    const std::string key = normalize_uuid(guid);
    std::unique_lock<std::mutex> lk(g_neoMutex);
    if (g_cmdGuidResp.find(key) != g_cmdGuidResp.end()) return;
    g_cmdGuidCv.wait_for(lk, std::chrono::milliseconds(timeout_ms), [&key] {
        return g_cmdGuidResp.find(key) != g_cmdGuidResp.end();
    });
}

int NeoCommandGuidWatchCount(void) {
    std::lock_guard<std::mutex> lk(g_neoMutex);
    return static_cast<int>(g_cmdGuidWatch.size());
}

// 聊天消费：{"player":..,"msg":..}（prism.wait_msg 依赖）。
char* ConsumeChat(void) {
    std::lock_guard<std::mutex> lk(g_neoMutex);
    if (g_chatQueue.empty()) return nullptr;
    std::string s = std::move(g_chatQueue.front());
    g_chatQueue.pop_front();
    return strdup_alloc(s);
}

// 「已有可消费的聊天消息」——必须与 ConsumeChat 的取数条件一致，否则等待方会被
// 唤醒后仍取不到数据，退化成忙等。
static bool have_chat_locked() {
    return !g_chatQueue.empty();
}

// 阻塞等待聊天消息到达（最多 timeout_ms 毫秒）；到达即刻返回。
// 调用方须在已释放 GIL 的状态下调用（内部会阻塞）。
void NeoWaitChat(int timeout_ms) {
    if (timeout_ms <= 0) return;
    std::unique_lock<std::mutex> lk(g_neoMutex);
    if (have_chat_locked()) return;
    // 同上：带谓词，虚假唤醒不会提前返回。
    g_chatCv.wait_for(lk, std::chrono::milliseconds(timeout_ms),
                      [&] { return have_chat_locked(); });
}

// 把一条聊天投递给最早的匹配等待者（先精确玩家、后任意玩家）。
// 返回 true 表示已被某个 waitMsg 取走（ConsumeChat 语义），
// 调用方不应再把同一条聊天派发给插件监听回调。
bool NeoOfferChatToWaiter(const char* player, const char* msg) {
    const std::string name = (player != nullptr) ? player : "";
    std::lock_guard<std::mutex> lk(g_neoMutex);
    ChatWaiter* target = nullptr;
    for (std::list<std::shared_ptr<ChatWaiter>>::iterator it = g_chatWaiters.begin();
         it != g_chatWaiters.end(); ++it) {
        if (!(*it)->done && !(*it)->cancelled && (*it)->player == name) {
            target = it->get();
            break;
        }
    }
    if (target == nullptr) {
        for (std::list<std::shared_ptr<ChatWaiter>>::iterator it = g_chatWaiters.begin();
             it != g_chatWaiters.end(); ++it) {
            if (!(*it)->done && !(*it)->cancelled && (*it)->player.empty()) {
                target = it->get();
                break;
            }
        }
    }
    if (target == nullptr) return false;
    target->message = (msg != nullptr) ? msg : "";
    target->done = true;
    g_chatWaiterCv.notify_all();
    return true;
}

// 注册等待者并阻塞到消息到达 / 超时 / 被同玩家的新等待者作废。
// 返回 strdup_alloc 的消息副本（调用方 FreeMem），无消息返回 nullptr。
// 调用方须在已释放 GIL 的状态下调用（内部会阻塞）。
char* NeoWaitPlayerChat(const char* player, int timeout_ms) {
    if (timeout_ms <= 0) return nullptr;
    const std::string name = (player != nullptr) ? player : "";
    std::unique_lock<std::mutex> lk(g_neoMutex);
    if (!name.empty()) {
        // 菜单输入独占：同一玩家已有等待者时直接作废（旧 waitMsg 立即返回 nullptr），
        // 这样新菜单开始时旧菜单不会继续消费后续聊天。
        bool cancelled_any = false;
        for (std::list<std::shared_ptr<ChatWaiter>>::iterator it = g_chatWaiters.begin();
             it != g_chatWaiters.end(); ++it) {
            if (!(*it)->done && !(*it)->cancelled && (*it)->player == name) {
                (*it)->cancelled = true;
                cancelled_any = true;
            }
        }
        if (cancelled_any) g_chatWaiterCv.notify_all();
    }
    std::shared_ptr<ChatWaiter> waiter = std::make_shared<ChatWaiter>();
    waiter->player = name;
    g_chatWaiters.push_back(waiter);
    const std::chrono::steady_clock::time_point deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (!waiter->done && !waiter->cancelled) {
        if (g_chatWaiterCv.wait_until(lk, deadline) == std::cv_status::timeout) break;
    }
    for (std::list<std::shared_ptr<ChatWaiter>>::iterator it = g_chatWaiters.begin();
         it != g_chatWaiters.end(); ++it) {
        if (it->get() == waiter.get()) {
            g_chatWaiters.erase(it);
            break;
        }
    }
    if (waiter->cancelled || !waiter->done) return nullptr;
    return strdup_alloc(waiter->message);
}

//  命令发送

// 需要响应的命令：走 CommandRequest(77)，响应由 CommandOutput(79) 回到队列。
// ⚠ 原实现**丢掉 WritePacket 的返回值**：背压超时（500ms 水位）与包超长两种失败
static int send_command_need_response(const char* cmd, const char* retrieverID,
                                      CommandOriginType origin) {
    if (!cmd || !*cmd) return -1;
    std::shared_ptr<ConnectInstance> conn = g_connection_snapshot();
    if (!conn) {
        LOG(LOG_WARN, "[NeoLib] send_command: 连接已断开，命令被丢弃");
        return -1;
    }
    CommandRequest req;
    req.command    = cmd;
    req.RandomUUID = (retrieverID && *retrieverID) ? retrieverID : "";
    req.SetCommandOrigin(origin);
    int rc = conn->WritePacket(req);
    // 背压失败重试一次：-1 只发生在「高水位等满 500ms」或「已断开」。前者说明发送
    // 线程只是暂时落后（大结构/区块包在发），命令本身完全有效 —— 丢掉它就是一次
    // 静默缺块；再等一个 500ms 通常就能入队。已断开时第二次也立刻返回 -1，代价为零。
    if (rc == -1) {
        LOG(LOG_VERBOSE, "[NeoLib] send_command 背压失败，重试一次：", cmd);
        rc = conn->WritePacket(req);
    }
    if (rc != 0) {
        LOG(LOG_WARN, "[NeoLib] send_command 投递失败 rc=", rc, " cmd=", cmd);
    }
    return rc;
}

void SendWebSocketCommandNeedResponse(char* cmd, char* retrieverID) {
    send_command_need_response(cmd, retrieverID, CommandOriginType::AutomationPlayer);
}

void SendPlayerCommandNeedResponse(char* cmd, char* retrieverID) {
    send_command_need_response(cmd, retrieverID, CommandOriginType::Player);
}

// 不需要响应的命令：走 SettingsCommand(140)，SuppressOutput 抑制回显
static int send_command_omit(const char* cmd, bool suppress) {
    if (!cmd || !*cmd) return -1;
    std::shared_ptr<ConnectInstance> conn = g_connection_snapshot();
    if (!conn) {
        LOG(LOG_WARN, "[NeoLib] send_command: 连接已断开，命令被丢弃");
        return -1;
    }
    SettingsCommand sc;
    sc.command       = cmd;
    sc.SuppressOutput = suppress;
    int rc = conn->WritePacket(sc);
    if (rc == -1) rc = conn->WritePacket(sc);   // 背压重试一次，理由同上
    if (rc != 0) {
        LOG(LOG_WARN, "[NeoLib] send_command(omit) 投递失败 rc=", rc, " cmd=", cmd);
    }
    return rc;
}

// ---- WO 指令通道：合并 + 限速 ----
// 下沉自 前置_WO指令通道修复 v0.0.4。网易租赁服对 SettingsCommand(140)（"wo" 通道）
// 的频控比 CommandRequest(77)（"ws" 通道）更严：高频逐条直发会被吞包甚至 bad_packet。
// 这里把 sendwocmd 统一改走 ws 通道，并做三件事（阈值与插件一致）：
//   ① tellraw 超过 340 字节且正文含换行 → 按行拆成多条；
//   ② 40ms 窗口内「同前缀（同目标）」的 tellraw 合并成一条；
//   ③ 相邻两条发送间隔 260ms。
// ⚠ 这段位于 extern "C" 区内，但返回 std::string，必须显式切回 C++ 链接，
//   否则触发 C4190「指定 C 链接但返回与 C 不兼容的类型」。
extern "C++" {
namespace {

constexpr size_t kWoTellrawMaxBytes    = 340;
constexpr int    kWoCoalesceWindowMs   = 40;
constexpr int    kWoDispatchIntervalMs = 260;
constexpr size_t kWoMaxQueue           = 2048;

// 解析单段 rawtext tellraw：prefix = '{' 之前的原文，text = rawtext[0].text。
// 只接受插件自身产出的形式（rawtext 恰 1 段、元素含字符串 text），与插件
// parse_simple_tellraw 的判定完全一致；其余命令一律不拆分、不合并。
bool wo_parse_simple_tellraw(const std::string& cmd, std::string& prefix, std::string& text) {
    const size_t ns = cmd.find_first_not_of('/');          // 等价 Python cmd.lstrip("/")
    if (ns == std::string::npos) return false;
    if (cmd.compare(ns, 8, "tellraw ") != 0) return false;
    const size_t json_start = cmd.find("{");
    if (json_start == std::string::npos || json_start == 0) return false;

    Json::CharReaderBuilder rb;
    Json::Value root;
    std::string errs;
    std::unique_ptr<Json::CharReader> reader(rb.newCharReader());
    if (!reader->parse(cmd.c_str() + json_start, cmd.c_str() + cmd.size(), &root, &errs)) {
        return false;
    }
    if (!root.isObject()) return false;
    const Json::Value& raw = root["rawtext"];
    if (!raw.isArray() || raw.size() != 1) return false;
    const Json::Value& item = raw[0];
    if (!item.isObject() || !item["text"].isString()) return false;
    prefix = cmd.substr(0, json_start);
    text   = item["text"].asString();
    return true;
}

std::string wo_build_tellraw(const std::string& prefix, const std::string& text) {
    Json::Value item;
    item["text"] = text;
    Json::Value root;
    root["rawtext"].append(item);
    Json::StreamWriterBuilder wb;
    wb["indentation"] = "";
    wb["emitUTF8"]    = true;   // 中文原样输出：\uXXXX 转义会把 340B 预算膨胀数倍
    return prefix + Json::writeString(wb, root);
}

// 超过 340 字节且正文含换行 → 按行拆（与插件 split_oversized_tellraw 同义）。
void wo_split_oversized(const std::string& cmd, std::vector<std::string>& out) {
    if (cmd.size() <= kWoTellrawMaxBytes) { out.push_back(cmd); return; }
    std::string prefix, text;
    if (!wo_parse_simple_tellraw(cmd, prefix, text) ||
        text.find('\n') == std::string::npos) {
        out.push_back(cmd);
        return;
    }
    std::vector<std::string> parts;
    size_t start = 0;
    for (;;) {
        const size_t nl = text.find('\n', start);
        const std::string line = (nl == std::string::npos)
                                     ? text.substr(start)
                                     : text.substr(start, nl - start);
        if (!line.empty()) parts.push_back(wo_build_tellraw(prefix, line));  // 丢弃空行
        if (nl == std::string::npos) break;
        start = nl + 1;
    }
    if (parts.empty()) out.push_back(cmd);
    else out.insert(out.end(), parts.begin(), parts.end());
}

// 单后台线程：取队列 → 聚窗合并 → 限速发送。
// 停止由静态析构触发（进程退出时 join），退出期不再发包。
class WoPacedDispatcher {
public:
    static WoPacedDispatcher& instance() {
        static WoPacedDispatcher d;
        return d;
    }

    void enqueue(const std::string& cmd) {
        if (cmd.empty()) return;
        std::vector<std::string> parts;
        wo_split_oversized(cmd, parts);
        {
            std::lock_guard<std::mutex> lk(m_mtx);
            for (auto& p : parts) {
                if (m_queue.size() >= kWoMaxQueue) {
                    LOG(LOG_WARN, "[NeoLib] WO 指令队列已满(2048)，丢弃一条");
                    continue;
                }
                m_queue.push_back(std::move(p));
            }
        }
        m_cv.notify_one();
    }

private:
    WoPacedDispatcher() : m_worker([this] { worker_loop(); }) {}

    ~WoPacedDispatcher() {
        {
            std::lock_guard<std::mutex> lk(m_mtx);
            m_stop = true;
        }
        m_cv.notify_all();
        if (m_worker.joinable()) m_worker.join();
    }

    void worker_loop() {
        for (;;) {
            std::string first;
            {
                std::unique_lock<std::mutex> lk(m_mtx);
                m_cv.wait(lk, [this] {
                    return m_stop || !m_pending.empty() || !m_queue.empty();
                });
                if (m_stop) return;
                if (!m_pending.empty()) {
                    first.swap(m_pending);
                } else {
                    first = std::move(m_queue.front());
                    m_queue.pop_front();
                }
            }
            dispatch_one(coalesce_tellraw(first));
            {
                std::unique_lock<std::mutex> lk(m_mtx);
                m_cv.wait_for(lk, std::chrono::milliseconds(kWoDispatchIntervalMs),
                              [this] { return m_stop; });
                if (m_stop) return;
            }
        }
    }

    // 40ms 内把同前缀 tellraw 的正文用换行拼起来；超出 340B 或前缀不同则留到下一条。
    std::string coalesce_tellraw(const std::string& first_cmd) {
        std::string prefix, acc;
        if (!wo_parse_simple_tellraw(first_cmd, prefix, acc)) return first_cmd;
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::milliseconds(kWoCoalesceWindowMs);
        std::unique_lock<std::mutex> lk(m_mtx);
        for (;;) {
            if (!m_cv.wait_until(lk, deadline, [this] {
                    return m_stop || !m_pending.empty() || !m_queue.empty();
                })) {
                break;                              // 窗口内没有新指令
            }
            if (m_stop) break;
            std::string nxt;
            if (!m_pending.empty()) {
                nxt.swap(m_pending);
            } else {
                nxt = std::move(m_queue.front());
                m_queue.pop_front();
            }
            std::string np, nt;
            if (!wo_parse_simple_tellraw(nxt, np, nt) || np != prefix) {
                m_pending = std::move(nxt);         // 目标不同：留给下一条
                break;
            }
            const std::string cand = acc + "\n" + nt;
            if (wo_build_tellraw(prefix, cand).size() > kWoTellrawMaxBytes) {
                m_pending = std::move(nxt);         // 合并后超长：留给下一条
                break;
            }
            acc = cand;
        }
        return wo_build_tellraw(prefix, acc);
    }

    // ws 通道（CommandRequest 77，AutomationPlayer）= 插件的 sendwscmd(waitForResp=False)。
    // retrieverID 用自增序号生成唯一值：空串会让服务端把响应归到同一个 uuid 下，
    // 污染按 uuid 分发的命令响应队列。
    void dispatch_one(const std::string& cmd) {
        if (cmd.empty()) return;
        static std::atomic<uint64_t> seq{0};
        const std::string rid = fmt("wo-%llu",
                                    (unsigned long long)seq.fetch_add(1) + 1);
        send_command_need_response(cmd.c_str(), rid.c_str(),
                                   CommandOriginType::AutomationPlayer);
    }

    std::mutex               m_mtx;
    std::condition_variable  m_cv;
    std::deque<std::string>  m_queue;
    std::string              m_pending;
    bool                     m_stop = false;
    std::thread              m_worker;   // 必须最后声明：线程启动时其余成员已就绪
};

}  // namespace
}  // extern "C++"

// 以下四个入口原本是**两对逐行相同的别名**：
// 它们是不同历史时期的 Python 绑定名，都被外部插件直接调，所以不能删；
void SendWebSocketCommandOmitResponse(char* cmd) {
    send_command_omit(cmd, true);
}

void SendPlayerCommandOmitResponse(char* cmd) {
    SendWebSocketCommandOmitResponse(cmd);   // 同义：保留别名，不重复实现
}

void SendWOCommand(char* cmd) {
    // 原实现直发 SettingsCommand(140)。下沉插件修复后：改为聚窗合并 + 260ms 限速，
    // 并改走 ws 通道（理由与阈值见上方 WoPacedDispatcher 注释）。
    if (!cmd || !*cmd) return;
    WoPacedDispatcher::instance().enqueue(cmd);
}

void SendSettingsCommand(const char* cmd) {
    // 保持 Vectorbuild 扩展的原始语义（SettingsCommand 140 直发），
    // 不随 sendwocmd 一起进入限速队列 —— 该入口不在插件的修复范围内。
    send_command_omit(cmd, false);
}

void SendPyRpcCommand(const char* json_data) {
    if (!json_data || !*json_data) return;
    std::shared_ptr<ConnectInstance> conn = g_connection_snapshot();
    if (!conn) return;
    PyRpc rpc;
    rpc.rpcdata = json_data;
    conn->WritePacket(rpc);
}

// JSON / Bytes 包装）整体下线。

//  数据包发送

// 发送已序列化的原始包体。
// 注意：调用方传入的应当是**不含包头**的负载，此处补 ID 变长整数前缀。
static char* send_raw_packet(int32_t packetID, const char* data, int32_t len) {
    // 包 ID 在线上是**变长整数**（varuint），不是单字节。
    if (packetID < 0 || packetID > 0x7FFFFFFF) {
        warn_once("send_*_game_packet: packetID 超出 0..0x7FFFFFFF");
        return strdup_alloc("{\"error\":\"packetID out of range\"}");
    }
    std::shared_ptr<ConnectInstance> conn = g_connection_snapshot();
    if (!conn) return strdup_alloc("{\"error\":\"not connected\"}");

    std::vector<uint8_t> pkt;
    pkt.reserve((size_t)(len > 0 ? len : 0) + 5);
    {
        uint8_t idBuf[5];
        const size_t idLen = BinaryWriter::uint_to_varint((uint64_t)packetID, idBuf);
        pkt.insert(pkt.end(), idBuf, idBuf + idLen);
    }
    if (len > 0 && data) pkt.insert(pkt.end(), data, data + len);
    conn->WritePacket(pkt);
    return strdup_alloc("{}");
}

char* SendGamePacket(GoInt packetID, char* jsonStr) {
    // neomega 语义：packetID + JSON 字符串 -> 包体
    const char* d = jsonStr ? jsonStr : "{}";
    return send_raw_packet((int32_t)packetID, d, (int32_t)strlen(d));
}

char* SendJsonGamePacket(int32_t packetID, const char* json_bytes, int32_t json_len) {
    return send_raw_packet(packetID, json_bytes, json_len);
}

char* SendMsgpackGamePacket(int32_t packetID, const char* mp_bytes, int32_t mp_len) {
    return send_raw_packet(packetID, mp_bytes, mp_len);
}

// 同上：SendCustomGamePacket ≡ SendBytesGamePacket（都直接转 send_raw_packet）。
// 两个名字都在 Python 绑定表里，故都保留，但只保留一份实现。
char* SendCustomGamePacket(int32_t packetID, const char* data, int32_t len) {
    return send_raw_packet(packetID, data, len);
}

char* SendBytesGamePacket(int32_t packetID, const char* data, int32_t len) {
    return SendCustomGamePacket(packetID, data, len);
}

// JsonStrAsIsGamePacketBytes: 把 JSON 原样作为包体发送。
// r0 = 错误字符串（nullptr 表示成功），r1 = 保留字段（原为 DLL 模块句柄，
// 现在无人需要，固定 0），r2 = 保留（nullptr）。
struct JsonStrAsIsGamePacketBytes_return JsonStrAsIsGamePacketBytes(GoInt packetID, char* jsonStr) {
    struct JsonStrAsIsGamePacketBytes_return ret;
    ret.r0 = nullptr;
    ret.r1 = 0;
    ret.r2 = nullptr;
    const char* d = jsonStr ? jsonStr : "{}";
    send_raw_packet((int32_t)packetID, d, (int32_t)strlen(d));
    return ret;
}

//  包监听 / 包名映射

void ListenAllPackets(void) {
    std::lock_guard<std::mutex> lk(g_neoMutex);
    if (g_listenAllPackets) return;   // upstream 会 panic，这里容忍重复调用
    g_listenAllPackets = true;
    g_listenAllPacketsAtomic.store(true, std::memory_order_release);
    LOG(LOG_INFO, "[NeoLib] ListenAllPackets: 已开启全包监听"
                  "（以 on_any_packet 事件投递原始包体）");
}

void ResetListenPacketsStatus(void) {
    std::lock_guard<std::mutex> lk(g_neoMutex);
    g_listenAllPackets = false;
    g_listenAllPacketsAtomic.store(false, std::memory_order_release);
}

// 包名 <-> ID 映射（数据源：PacketBase.h 的 ID* 宏）
// 定义在本文件末尾的匿名命名空间内，见 kPacketNameIdJsonBody()。
static const char* packet_name_id_body();

char* GetPacketNameIDMapping(void) {
    std::lock_guard<std::mutex> lk(g_neoMutex);
    if (!g_packetNameIdMapping.empty()) return strdup_alloc(g_packetNameIdMapping);
    return strdup_alloc(std::string("{") + packet_name_id_body() + "}");
}

// 收包热路径钩子。未监听时：一次 relaxed load 直接返回（无锁、无分配）。
uint8_t NeoOmegaListenAllPacketsActive(void) {
    return g_listenAllPacketsAtomic.load(std::memory_order_relaxed) ? 1 : 0;
}

// ConsumeMCPacketToMsgpack 已删除。全包监听改由 ConnectInstance 收包处直接
// engine.trigger("on_any_packet", packetId, payload) 推送（Network 层已依赖 engine，
// 避免 Core 反向依赖 Python 运行时，见 ClientInstance.h 同款说明）。

// neo_conn.py: SetPacketFilterMode(pkID, enabled) -> 错误串（"" 表示成功）
char* SetPacketFilterMode(int32_t pkID, uint8_t enabled) {
    std::lock_guard<std::mutex> lk(g_neoMutex);
    if (enabled) g_packetFilterDisabled.erase(pkID);
    else         g_packetFilterDisabled.insert(pkID);
    return strdup_alloc("");
}

//  机器人 / 玩家信息

// 机器人名字：进服前由 CallbackManager 写入启动器的 DisplayName 占位，
// PlayerList 到达后用服务端下发的本地玩家名覆盖（服务端可能改名）。
void NeoSetLocalPlayerName(const char* name) {
    if (!name || !*name) return;
    std::lock_guard<std::mutex> lk(g_neoMutex);
    if (g_local.name == name) return;
    g_local.name = name;
    g_local.valid = true;
    // 已缓存的基础信息同步刷新，避免缓存里仍是旧名字（名字只在进服/换服时变，非热路径）
    if (!g_botBasicInfo.empty()) g_botBasicInfo = build_bot_basic_info_locked();
}

char* GetClientMaintainedBotBasicInfo(void) {
    std::lock_guard<std::mutex> lk(g_neoMutex);
    if (!g_botBasicInfo.empty()) return strdup_alloc(g_botBasicInfo);
    // 兜底：用当前已知状态现场拼一份（字段名与 neomega 保持一致）
    return strdup_alloc(build_bot_basic_info_locked());
}

char* NeoGetLocalPlayerName(void) {
    std::lock_guard<std::mutex> lk(g_neoMutex);
    if (g_local.name.empty()) return nullptr;
    return strdup_alloc(g_local.name);
}

char* GetClientMaintainedExtendInfo(void) {
    std::lock_guard<std::mutex> lk(g_neoMutex);
    if (!g_botExtendInfo.empty()) return strdup_alloc(g_botExtendInfo);
    std::string s = fmt(
        "{\"BotHealth\":%s,\"BotAir\":%d,\"BotOnGround\":%d,\"BotFlying\":%d,"
        "\"BotSneaking\":%d,\"BotSprinting\":%d,\"BotDimension\":%d,"
        "\"BotYaw\":%s,\"BotPitch\":%s,\"BotHeadYaw\":%s}",
        jnum(g_local.health).c_str(), g_local.air,
        (g_local.flags & LF_ON_GROUND) ? 1 : 0,
        (g_local.flags & LF_FLYING) ? 1 : 0,
        (g_local.flags & LF_SNEAKING) ? 1 : 0,
        (g_local.flags & LF_SPRINTING) ? 1 : 0,
        g_local.dimension,
        jnum(g_local.yaw).c_str(), jnum(g_local.pitch).c_str(), jnum(g_local.head_yaw).c_str());
    return strdup_alloc(s);
}

// 使用计数：原实现用于多插件共享绑定玩家时的引用计数。
// 本进程内无跨进程绑定语义，保留接口、记录数值。表实体见文件上方表区
// （断线清零时需要它，故提前声明）。
void AddGPlayerUsingCount(char* uuid, GoInt delta) {
    if (!uuid || !*uuid) return;
    std::lock_guard<std::mutex> lk(g_neoMutex);
    int64_t& c = g_playerUsingCount[uuid];
    c += (int64_t)delta;
    if (c < 0) c = 0;
}

void ForceReleaseBindPlayer(char* uuidStr) {
    if (!uuidStr || !*uuidStr) return;
    std::lock_guard<std::mutex> lk(g_neoMutex);
    g_playerUsingCount.erase(uuidStr);
}

char* GetAllOnlinePlayers(void) {
    std::lock_guard<std::mutex> lk(g_neoMutex);
    std::string s = "[";
    // 先按在线人数预留（每人约 120 字节），避免逐条 += 反复扩容。
    s.reserve(2 + g_playersByUuid.size() * 128);
    bool first = true;
    for (auto& kv : g_playersByUuid) {
        const PlayerRec& r = kv.second;
        if (!r.online) continue;
        if (!first) s += ",";
        first = false;
        s += fmt("{\"name\":%s,\"uuid\":%s,\"xuid\":%s,\"entity_unique_id\":%lld,"
                 "\"runtime_id\":%lld,\"is_op\":%s,\"build_platform\":%d}",
                 jstr(r.name).c_str(), jstr(r.uuid).c_str(), jstr(r.xuid).c_str(),
                 (long long)r.entity_unique_id, (long long)r.runtime_id,
                 r.is_op ? "true" : "false", r.build_platform);
    }
    s += "]";
    return strdup_alloc(s);
}

// 批量导出在线玩家坐标（前置_循环获取玩家坐标 的 /querytarget @a 替代）。
// 机器人自身不在实体表：entity_unique_id 匹配 g_local 时回落本地坐标/朝向。
char* GetAllPlayersPos(void) {
    std::lock_guard<std::mutex> lk(g_neoMutex);
    std::string s = "{";
    s.reserve(2 + g_playersByUuid.size() * 96);
    bool first = true;
    for (auto& kv : g_playersByUuid) {
        const PlayerRec& r = kv.second;
        if (!r.online || r.entity_unique_id == 0) continue;

        // 显式初始化：下面只在 have==true 时使用，编译器对「continue 之后」的控制流
        // 推断不出这一点，/W4 会报 C4701（可能使用未初始化的局部变量）。
        double x = 0.0, y = 0.0, z = 0.0, yaw = 0.0;
        bool have = false;
        auto eit = g_entities.find(r.entity_unique_id);
        if (eit != g_entities.end()) {
            // 玩家列表的坐标同样是脚位（与 neolib.get_player_pos 同口径）
            x = eit->second.x; y = entity_feet_y(eit->second); z = eit->second.z;
            yaw = eit->second.yaw;
            have = true;
        } else if (r.entity_unique_id == g_local.entity_unique_id && g_local.valid) {
            x = g_local.x; y = eye_to_feet(g_local.y); z = g_local.z;
            yaw = g_local.yaw;
            have = true;
        }
        if (!have) continue;   // 位置尚未到达：与插件「拿不到就不发布」一致

        if (!first) s += ",";
        first = false;
        s += jstr(r.name);
        s += fmt(":{\"x\":%s,\"y\":%s,\"z\":%s,\"yRot\":%s,\"dimension\":%d}",
                 jnum(x).c_str(), jnum(y).c_str(), jnum(z).c_str(),
                 jnum(yaw).c_str(), g_local.dimension);
    }
    s += "}";
    return strdup_alloc(s);
}

char* GetPlayerByName(char* name) {
    if (!name || !*name) return nullptr;
    std::lock_guard<std::mutex> lk(g_neoMutex);
    auto it = g_uuidByName.find(name);
    if (it == g_uuidByName.end()) return nullptr;
    return strdup_alloc(it->second);
}

char* GetPlayerByUUID(char* uuid) {
    if (!uuid || !*uuid) return nullptr;
    std::lock_guard<std::mutex> lk(g_neoMutex);
    PlayerRec* r = findPlayerLocked(uuid);
    return r ? strdup_alloc(r->uuid) : nullptr;
}

//  玩家属性查询（uuidStr 可传 uuid 或 name）

// 统一的「按 uuid/name 取玩家记录」前置：key 为空或玩家不存在时返回 def
#define PLAYER_LOOKUP(key, def)                                          \
    if (!(key) || !*(key)) return (def);                                 \
    std::lock_guard<std::mutex> lk(g_neoMutex);                          \
    PlayerRec* r = findPlayerLocked(key);       \
    if (!r) return (def);

#define ABILITY_GETTER(fn, bit)                                   \
    GoUint8 fn(char* uuidStr) {                                   \
        PLAYER_LOOKUP(uuidStr, 0)                                  \
        return (r->abilities & (1u << (bit))) ? 1 : 0;             \
    }

#define ABILITY_SETTER(fn, bit)                                   \
    void fn(char* uuidStr, GoUint8 allow) {                       \
        if (!uuidStr || !*uuidStr) return;                         \
        std::lock_guard<std::mutex> lk(g_neoMutex);                \
        PlayerRec* r = findPlayerLocked(uuidStr); \
        if (!r) return;                                            \
        if (allow) r->abilities |= (1u << (bit));                   \
        else       r->abilities &= ~(1u << (bit));                  \
    }

char* PlayerName(char* uuidStr) {
    PLAYER_LOOKUP(uuidStr, nullptr)
    return strdup_alloc(r->name);
}

GoInt64 PlayerEntityUniqueID(char* uuidStr) {
    PLAYER_LOOKUP(uuidStr, 0)
    return (GoInt64)r->entity_unique_id;
}

GoInt64 PlayerLoginTime(char* uuidStr) {
    PLAYER_LOOKUP(uuidStr, 0)
    return (GoInt64)r->login_time;
}

char* PlayerPlatformChatID(char* uuidStr) {
    PLAYER_LOOKUP(uuidStr, nullptr)
    return strdup_alloc(r->platform_chat_id);
}

GoInt32 PlayerBuildPlatform(char* uuidStr) {
    PLAYER_LOOKUP(uuidStr, 0)
    return (GoInt32)r->build_platform;
}

char* PlayerSkinID(char* uuidStr) {
    PLAYER_LOOKUP(uuidStr, nullptr)
    return strdup_alloc(r->skin_id);
}

ABILITY_GETTER(PlayerCanBuild,            AB_BUILD)
ABILITY_SETTER(PlayerSetBuild,            AB_BUILD)
ABILITY_GETTER(PlayerCanMine,             AB_MINE)
ABILITY_SETTER(PlayerSetMine,             AB_MINE)
ABILITY_GETTER(PlayerCanDoorsAndSwitches, AB_DOORS_SWITCHES)
ABILITY_SETTER(PlayerSetDoorsAndSwitches, AB_DOORS_SWITCHES)
ABILITY_GETTER(PlayerCanOpenContainers,   AB_OPEN_CONTAINERS)
ABILITY_SETTER(PlayerSetOpenContainers,   AB_OPEN_CONTAINERS)
ABILITY_GETTER(PlayerCanAttackPlayers,    AB_ATTACK_PLAYERS)
ABILITY_SETTER(PlayerSetAttackPlayers,    AB_ATTACK_PLAYERS)
ABILITY_GETTER(PlayerCanAttackMobs,       AB_ATTACK_MOBS)
ABILITY_SETTER(PlayerSetAttackMobs,       AB_ATTACK_MOBS)
ABILITY_GETTER(PlayerCanOperatorCommands, AB_OPERATOR)
ABILITY_SETTER(PlayerSetOperatorCommands, AB_OPERATOR)
ABILITY_GETTER(PlayerCanTeleport,         AB_TELEPORT)
ABILITY_SETTER(PlayerSetTeleport,         AB_TELEPORT)

GoUint8 PlayerStatusInvulnerable(char* uuidStr) {
    PLAYER_LOOKUP(uuidStr, 0)
    return (r->abilities & (1u << AB_INVULNERABLE)) ? 1 : 0;
}

GoUint8 PlayerStatusFlying(char* uuidStr) {
    PLAYER_LOOKUP(uuidStr, 0)
    return (r->abilities & (1u << AB_FLYING)) ? 1 : 0;
}

GoUint8 PlayerStatusMayFly(char* uuidStr) {
    PLAYER_LOOKUP(uuidStr, 0)
    return (r->abilities & (1u << AB_MAY_FLY)) ? 1 : 0;
}

char* PlayerDeviceID(char* uuidStr) {
    PLAYER_LOOKUP(uuidStr, nullptr)
    // 数据源：AddPlayer(12) 包尾的网易扩展字段 -> CallbackManager::onAddPlayer
    // -> NeoSetPlayerDeviceID。服务端未下发该字段时为空串（与 neomega 的
    // C.CString("") 行为一致），而不是 nullptr —— Python 侧按 bytes 消费。
    return strdup_alloc(r->device_id);
}

GoUint64 PlayerEntityRuntimeID(char* uuidStr) {
    PLAYER_LOOKUP(uuidStr, 0)
    // runtime_id 与 entity_unique_id 的对应关系由 AddPlayer(12) 建立（NeoUpsertEntity）
    auto it = g_entities.find(r->entity_unique_id);
    return (GoUint64)((it == g_entities.end()) ? 0 : it->second.runtime_id);
}

GoUint8 PlayerIsOP(char* uuidStr) {
    PLAYER_LOOKUP(uuidStr, 0)
    return r->is_op ? 1 : 0;
}

GoUint8 PlayerOnline(char* uuidStr) {
    PLAYER_LOOKUP(uuidStr, 0)
    return r->online ? 1 : 0;
}

void PlayerChat(char* uuidStr, char* msg) {
    if (!uuidStr || !msg) return;
    std::string name;
    {
        std::lock_guard<std::mutex> lk(g_neoMutex);
        PlayerRec* r = findPlayerLocked(uuidStr);
        if (!r) return;
        name = r->name;
    }
    // S57：msg 直接拼进 JSON 文本，引号/反斜杠会破坏结构，还能注入额外的 rawtext
    // 组件伪造显示内容。改用同文件已有的 jstr()（含控制字符转义）。
    send_command_omit(("tellraw " + name + " {\"rawtext\":[{\"text\":" +
                       jstr(msg) + "}]}").c_str(), true);
}

void PlayerTitle(char* uuidStr, char* title, char* subTitle) {
    if (!uuidStr || !title) return;
    std::string name;
    {
        std::lock_guard<std::mutex> lk(g_neoMutex);
        PlayerRec* r = findPlayerLocked(uuidStr);
        if (!r) return;
        name = r->name;
    }
    // S57：同 PlayerChat —— 文本必须按 JSON 字符串转义。
    send_command_omit(("titleraw " + name + " title {\"rawtext\":[{\"text\":" +
                       jstr(title) + "}]}").c_str(), true);
    if (subTitle && *subTitle) {
        send_command_omit(("titleraw " + name + " subtitle {\"rawtext\":[{\"text\":" +
                           jstr(subTitle) + "}]}").c_str(), true);
    }
}

void PlayerActionBar(char* uuidStr, char* actionBar) {
    if (!uuidStr || !actionBar) return;
    std::string name;
    {
        std::lock_guard<std::mutex> lk(g_neoMutex);
        PlayerRec* r = findPlayerLocked(uuidStr);
        if (!r) return;
        name = r->name;
    }
    // S57：同上。
    send_command_omit(("titleraw " + name + " actionbar {\"rawtext\":[{\"text\":" +
                       jstr(actionBar) + "}]}").c_str(), true);
}

// 单次消费语义，载体是 g_inputInterceptors + 拉式队列）。插件侧改为订阅
// engine 的 on_text 事件并自行做「下一条」状态机。

// 机器人动作 / 方块操作（M25）
// 上游契约 = neomega modules/bot_action/{bot_action.go, high_level.go}

// UseItemActionClickAir / ClickBlock（协议 UseItemTransactionData.action_type）
constexpr int kInvTxClickBlock = 0;
constexpr int kInvTxClickAir   = 1;

// PlayerAction 的 action 值（协议 Action 映射；upstream 的常量名 → 1.21 数值）：
//   PlayerActionDropItem            -> 4  （drop_item）
//   PlayerActionStartBuildingBlock  -> 25 （interact_block）
constexpr int kPlayerActionDropItem          = 4;
constexpr int kPlayerActionStartBuildingBlock = 25;

// 取窗口 0（玩家背包）第 slot 格的副本。false = 窗口内容尚未收到，或越界。
// 注意：服务端下发的是「快捷栏在窗口 0 的前 9 格」这一既有约定
//（neomega maintained_info.go 直接按 Content 下标建索引，未做重排）。
static bool inventory_slot_copy(uint8_t slot, SlotItem& out) {
    std::vector<SlotItem> slots;
    if (!BlockDataStore::GetInventory(slots)) return false;
    if (slot >= slots.size()) return false;
    out = slots[slot];
    return true;
}

// neonmega MaintainedGameInfo.NextItemRequestID：初值 1，每次 -2 ⇒ -1 / -3 / -5 ...
static int32_t next_item_request_id() {
    return g_itemRequestIDCounter.fetch_sub(2) - 2;
}

// 「让服务端认为手上拿的是第 slot 格」（neomega ensureHotBar）。
// 不做本地缓存比较：调用方可能刚被别的插件切过槽，无条件发一次代价极小且服务端幂等。
static void send_select_hotbar(ConnectInstance* conn, uint8_t slot) {
    if (!conn || slot > 8) return;
    PlayerHotBar hb;
    hb.SelectedSlot = slot;
    hb.WindowID     = 0;
    hb.SelectSlot   = true;
    conn->WritePacket(hb);
}

// 发一次 ItemStackRequest 事务并等 ItemStackResponse（最多 timeout_ms）。
// 成功返回 true 并把整包响应写进 out；失败原因写进 err（与 neomega 的 error 字符串同义）。
static bool run_item_stack_txn(ConnectInstance* conn,
                               const std::vector<ItemStackRequestEntry>& reqs,
                               std::vector<ItemStackResponseEntry>& out,
                               std::string& err, int timeout_ms) {
    if (!conn) { err = "not connected"; return false; }

    // 先验证 action 类型都被本文件覆盖 —— 有任一不支持就**一个字节都不发**，
    // 而不是发半个包让服务端解析错位（错位包会被服务端直接踢掉）。
    for (size_t i = 0; i < reqs.size(); i++) {
        for (size_t j = 0; j < reqs[i].Actions.size(); j++) {
            if (!ItemStackRequest::IsActionSupported(reqs[i].Actions[j].Type)) {
                err = "unsupported item stack request action";
                return false;
            }
        }
    }

    std::shared_ptr<ItemStackTxn> txn = std::make_shared<ItemStackTxn>();
    txn->needIds.reserve(reqs.size());
    for (size_t i = 0; i < reqs.size(); i++) txn->needIds.push_back(reqs[i].RequestID);
    {
        std::lock_guard<std::mutex> lk(g_neoMutex);
        if (g_itemStackTxn) { err = "another item stack request is in progress"; return false; }
        g_itemStackTxn = txn;
    }

    // ★ RAII：任何提前返回 / 异常都必须把 g_itemStackTxn 清掉 ★
    // 手工 reset 一旦被 `out = txn->responses` 的 bad_alloc 之类岔开，全局事务会
    // 永久挂在「进行中」，之后每一件物品都只能拿到 "another item stack request is
    // in progress" —— 整个锻造/装箱链静默失效，只能重启客户端。
    struct TxnGuard {
        std::shared_ptr<ItemStackTxn> mine;
        ~TxnGuard() {
            std::lock_guard<std::mutex> lk(g_neoMutex);
            // 只清「自己这一个」：万一期间已被别人换掉，不能把新事务一起拆了。
            if (g_itemStackTxn && g_itemStackTxn == mine) {
                g_itemStackTxn->done = true;
                g_itemStackTxn.reset();
            }
        }
    } txnGuard{ txn };

    ItemStackRequest pkt;
    pkt.Requests = reqs;
    conn->WritePacket(pkt);

    // 等到「本事务请求的每个 RequestID 都有应答」为止 —— 应答可能分多个包到达。
    // 上游 neomega 假设一次到齐、直接下标取 resps[0..2]；本服会拆包，必须自己凑齐。
    std::unique_lock<std::mutex> lk(g_neoMutex);
    const bool ok = g_itemStackCv.wait_for(
        lk, std::chrono::milliseconds(timeout_ms),
        [&txn] { return txn->matched >= txn->needIds.size(); });
    if (ok) {
        out = std::move(txn->responses);       // 凑齐了：整个搬走，不再复制
    } else {
        out = txn->responses;                  // 超时：把已到的部分交给调用方（多半用不上）
        err = "timeout in getting item stack response";
        lk.unlock();
        return false;
    }
    lk.unlock();
    return true;
}

// 容器槽位改写（engine.itemStackMove / itemTransfer 的正式路径）
// （实测物品位置不动、NBT 不变、无回包）。1.16+ 的容器内物品变更必须走
char* NeoContainerSlotRequest(uint8_t windowId, uint8_t containerId, uint8_t srcSlot,
                              int32_t srcStackId, uint8_t count, const void* newItem,
                              uint8_t dstSlot, int32_t dstStackId,
                              int32_t craftOutputContainer, int32_t timeoutMs,
                              int32_t* outStatus, int32_t* outNewStackId,
                              int32_t* outRespContainerId) {
    if (outStatus) *outStatus = -1;
    if (outNewStackId) *outNewStackId = 0;
    if (outRespContainerId) *outRespContainerId = -1;

    if (count == 0) return strdup_alloc("item count is zero");

    std::shared_ptr<ConnectInstance> conn = g_connection_snapshot();
    if (!conn) return strdup_alloc("{\"error\":\"not connected\"}");

    ItemStackRequestEntry req;
    req.RequestID = next_item_request_id();

    StackRequestAction take;
    take.Type  = kSRTake;
    take.Count = count;

    if (newItem) {
        // ① 上报自定义结果物品（服务端把它放进 created_output 的 0x32 槽）
        StackRequestAction craft;
        craft.Type = kSRCraftResults;
        craft.ResultItems.push_back(*static_cast<const SlotItem*>(newItem));
        craft.TimesCrafted = 1;
        req.Actions.push_back(craft);

        // ② 消耗源槽物品（等价于附魔台「旧物品被吃掉」）
        StackRequestAction consume;
        consume.Type            = kSRConsume;
        consume.Count           = count;
        consume.Source.ContainerID = containerId;
        consume.Source.Slot        = srcSlot;
        consume.Source.StackID     = srcStackId;
        req.Actions.push_back(consume);

        // ③ 从 created_output 取走结果，落到目标槽。
        //    服务端给「本次结果」分配的 stack id 就是 request id（上游同写法）。
        take.Source.ContainerID = static_cast<uint8_t>(craftOutputContainer);
        take.Source.Slot        = 0x32;
        take.Source.StackID     = req.RequestID;
        take.Destination.ContainerID = containerId;
        take.Destination.Slot        = dstSlot;
        take.Destination.StackID     = (dstSlot == srcSlot) ? 0 : dstStackId;
    }
    else {
        take.Source.ContainerID = containerId;
        take.Source.Slot        = srcSlot;
        take.Source.StackID     = srcStackId;
        take.Destination.ContainerID = containerId;
        take.Destination.Slot        = dstSlot;
        take.Destination.StackID     = dstStackId;
    }
    req.Actions.push_back(take);

    std::vector<ItemStackRequestEntry> reqs;
    reqs.push_back(req);

    std::vector<ItemStackResponseEntry> resps;
    std::string err;
    if (!run_item_stack_txn(conn.get(), reqs, resps, err, timeoutMs)) {
        return strdup_alloc(err);
    }
    if (resps.empty() || resps[0].RequestID != req.RequestID) {
        return strdup_alloc("no item stack response matched the request id");
    }

    if (outStatus) *outStatus = resps[0].Status;
    if (!resps[0].Containers.empty() && outRespContainerId) {
        *outRespContainerId = resps[0].Containers[0].SlotType;
    }
    // 目标槽在响应里的新 stack id（0 = 该格已空 / 响应没带该容器）
    if (outNewStackId) {
        for (size_t i = 0; i < resps[0].Containers.size(); i++) {
            const ItemStackResponseContainer& cont = resps[0].Containers[i];
            if (cont.SlotType != containerId) continue;
            for (size_t j = 0; j < cont.Slots.size(); j++) {
                if (cont.Slots[j].Slot == dstSlot) *outNewStackId = cont.Slots[j].ItemStackID;
            }
        }
    }
    if (resps[0].Status != 0) {
        std::string msg = fmt("server rejected item stack request (window=%u container=%u status=%u)",
                              (unsigned)windowId, (unsigned)containerId,
                              (unsigned)resps[0].Status);
        return strdup_alloc(msg);
    }
    return nullptr;
}

// 把一条响应的容器/槽明细写进日志（定义在后面）。
static void log_resp_containers(const char* tag, const ItemStackResponseEntry& e);

// 通用跨容器转移 + 「在合成类界面里造物品」
// 因此「改箱子物品的 NBT」必须绕一圈：
static void apply_item_stack_response_to_store(const ItemStackResponseEntry& e,
                                               bool resyncHeld = true) {
    if (e.Status != 0) return;
    for (size_t i = 0; i < e.Containers.size(); i++) {
        const ItemStackResponseContainer& cont = e.Containers[i];
        for (size_t j = 0; j < cont.Slots.size(); j++) {
            const ItemStackResponseSlotInfo& si = cont.Slots[j];
            BlockDataStore::ApplyStackResponseSlot(cont.SlotType, si.Slot, si.ItemStackID, si.Count);
        }
    }
    // 背包镜像被 ItemStackRequest 改写（.取物 / .存箱 …）后同步「机器人手持」广播。
    // ★ 批量路径传 false ★：一批 N 条应答里每件都广播一次，就是 N 组
    // PlayerHotBar+MobEquipment 白包（27 件的批量搬运实测多出 ~50 个包），
    // 而最终手持只取决于批处理结束后的那一次状态 —— 由调用方在循环外补一次。
    if (resyncHeld) EngineResyncHeldItem();
}

char* NeoItemStackTransfer(uint8_t srcContainer, uint8_t srcSlot, int32_t srcStackId,
                           uint8_t dstContainer, uint8_t dstSlot, int32_t dstStackId,
                           uint8_t count, const void* newItem,
                           int32_t craftOutContainer, int32_t timeoutMs,
                           int32_t* outStatus, int32_t* outDstStackId,
                           int32_t* outSrcStackId) {
    if (outStatus) *outStatus = -1;
    if (outDstStackId) *outDstStackId = 0;
    if (outSrcStackId) *outSrcStackId = 0;

    if (count == 0) return strdup_alloc("item count is zero");

    std::shared_ptr<ConnectInstance> conn = g_connection_snapshot();
    if (!conn) return strdup_alloc("{\"error\":\"not connected\"}");

    ItemStackRequestEntry req;
    req.RequestID = next_item_request_id();

    // 结果物品（newItem != nullptr 时才有）：服务端把它放进 created_output 的 0x32 槽
    if (newItem) {
        StackRequestAction craft;
        craft.Type = kSRCraftResults;
        craft.ResultItems.push_back(*static_cast<const SlotItem*>(newItem));
        craft.TimesCrafted = 1;
        req.Actions.push_back(craft);

        StackRequestAction consume;
        consume.Type               = kSRConsume;
        consume.Count              = count;
        consume.Source.ContainerID = srcContainer;
        consume.Source.Slot        = srcSlot;
        consume.Source.StackID     = srcStackId;
        req.Actions.push_back(consume);

        // created_output 的「本次结果」stack id = 本请求的 request id（上游同写法）
        StackRequestAction place;
        place.Type                  = kSRPlace;
        place.Count                 = count;
        place.Source.ContainerID    = static_cast<uint8_t>(craftOutContainer);
        place.Source.Slot           = 0x32;
        place.Source.StackID        = req.RequestID;
        place.Destination.ContainerID = dstContainer;
        place.Destination.Slot        = dstSlot;
        place.Destination.StackID     = dstStackId;
        req.Actions.push_back(place);
    }
    else {
        StackRequestAction take;
        take.Type                  = kSRTake;
        take.Count                 = count;
        take.Source.ContainerID    = srcContainer;
        take.Source.Slot           = srcSlot;
        take.Source.StackID        = srcStackId;
        take.Destination.ContainerID = dstContainer;
        take.Destination.Slot        = dstSlot;
        take.Destination.StackID     = dstStackId;
        req.Actions.push_back(take);
    }

    std::vector<ItemStackRequestEntry> reqs;
    reqs.push_back(req);

    std::vector<ItemStackResponseEntry> resps;
    std::string err;
    if (!run_item_stack_txn(conn.get(), reqs, resps, err, timeoutMs)) {
        return strdup_alloc(err);
    }
    if (resps.empty() || resps[0].RequestID != req.RequestID) {
        return strdup_alloc("no item stack response matched the request id");
    }

    if (outStatus) *outStatus = resps[0].Status;
    log_resp_containers(resps[0].Status == 0 ? "transferOk" : "transferReject", resps[0]);
    if (resps[0].Status != 0) {
        // created_output 容器号在网易端有 60/61 两种可能（1.20.10=61，Bedrock=60）。
        // 附魔阶段 NeoEnchantViaScreen 已有 61→60 兜底，搬运阶段漏了：
        // forge 后带 newItem 的搬运走 craftResults + place.Source=61/0x32，
        // 898 服务端拒 status=50/containers:none。这里补同样的兜底（只一步）。
        if (newItem && craftOutContainer == 61) {
            return NeoItemStackTransfer(srcContainer, srcSlot, srcStackId,
                                        dstContainer, dstSlot, dstStackId, count,
                                        newItem, 60, timeoutMs,
                                        outStatus, outDstStackId, outSrcStackId);
        }
    }
    apply_item_stack_response_to_store(resps[0]);

    // 响应里逐容器逐槽回填 stack id：
    //   目标槽 -> outDstStackId（新物品的 network id，后续步骤要拿它当源 stack id）
    //   源槽   -> outSrcStackId（被 consume / 搬空后通常为 0）
    for (size_t i = 0; i < resps[0].Containers.size(); i++) {
        const ItemStackResponseContainer& cont = resps[0].Containers[i];
        for (size_t j = 0; j < cont.Slots.size(); j++) {
            const ItemStackResponseSlotInfo& si = cont.Slots[j];
            if (cont.SlotType == dstContainer && si.Slot == dstSlot) {
                if (outDstStackId) *outDstStackId = si.ItemStackID;
            }
            if (cont.SlotType == srcContainer && si.Slot == srcSlot) {
                if (outSrcStackId) *outSrcStackId = si.ItemStackID;
            }
        }
    }
    return nullptr;
}

// 从一条 ItemStackResponse 里取某容器某槽的 stack network id。
// 响应只回「被本次请求影响到的槽」，所以查不到是正常情况（返回 false，调用方回退）。
static bool find_resp_stack_id(const ItemStackResponseEntry& e, uint8_t containerId,
                               uint8_t slot, int32_t& outId) {
    for (size_t i = 0; i < e.Containers.size(); i++) {
        const ItemStackResponseContainer& cont = e.Containers[i];
        if (cont.SlotType != containerId) continue;
        for (size_t j = 0; j < cont.Slots.size(); j++) {
            if (cont.Slots[j].Slot != slot) continue;
            outId = cont.Slots[j].ItemStackID;
            return true;
        }
    }
    return false;
}

// ============ 批量搬运 / 批量改名：一个包塞 N 条请求，一次往返 ============
// 实测（2026-12-11 22:57 日志）每一条 ItemStackRequest 往返 ≈ 90ms（服务端按 tick
// 处理），27 件物品逐个搬就是 2.5s、逐个改名就是 4.2s。这些请求彼此**不依赖**
// （不同源槽、不同目标槽），完全没有理由排队等：本服已实证「同一个
// ItemStackRequest(147) 包里放多条请求」可行（NeoEnchantViaScreen 就是这么发的）。
//
// 单条被拒不影响其它条：status 逐条回给调用方，插件只对失败条目回退单条路径。

// 批量 Take：srcContainer 的若干槽 → dstContainer 的若干槽，一次发包。
// 返回 nullptr = 已送达（逐条 status 看 outStatus），否则是传输层错误串。
char* NeoItemStackTransferBatch(uint8_t srcContainer, uint8_t dstContainer,
                                const int32_t* srcSlots, const int32_t* srcStackIds,
                                const int32_t* dstSlots, const int32_t* dstStackIds,
                                const int32_t* counts, int32_t n, int32_t timeoutMs,
                                int32_t* outStatus, int32_t* outDstStackId,
                                int32_t* outSrcStackId) {
    if (n <= 0) return strdup_alloc("batch is empty");
    std::shared_ptr<ConnectInstance> conn = g_connection_snapshot();
    if (!conn) return strdup_alloc("{\"error\":\"not connected\"}");

    std::vector<ItemStackRequestEntry> reqs;
    std::vector<int32_t> reqIds;
    reqs.reserve((size_t)n);
    reqIds.reserve((size_t)n);
    for (int32_t i = 0; i < n; ++i) {
        if (counts[i] < 1 || counts[i] > 255) {
            return strdup_alloc("item count out of range");
        }
        ItemStackRequestEntry req;
        req.RequestID = next_item_request_id();
        StackRequestAction take;
        take.Type                     = kSRTake;
        take.Count                    = (uint8_t)counts[i];
        take.Source.ContainerID       = srcContainer;
        take.Source.Slot              = (uint8_t)srcSlots[i];
        take.Source.StackID           = srcStackIds[i];
        take.Destination.ContainerID  = dstContainer;
        take.Destination.Slot         = (uint8_t)dstSlots[i];
        take.Destination.StackID      = dstStackIds[i];
        req.Actions.push_back(take);
        // 先取出 ID 再移动：ItemStackRequestEntry 里含动作表（每个动作带 SlotItem/Extra），
        // 27 件的批量搬运若逐条复制就是 27 次深拷贝。
        const int32_t newId = req.RequestID;
        reqs.push_back(std::move(req));
        reqIds.push_back(newId);
    }

    std::vector<ItemStackResponseEntry> resps;
    std::string err;
    if (!run_item_stack_txn(conn.get(), reqs, resps, err, timeoutMs)) {
        return strdup_alloc(err);
    }

    int okCount = 0;
    int applied = 0;          // 真正写进镜像账本的应答条数（决定要不要补一次手持重播）
    for (int32_t i = 0; i < n; ++i) {
        if (outStatus) outStatus[i] = -1;
        if (outDstStackId) outDstStackId[i] = 0;
        if (outSrcStackId) outSrcStackId[i] = 0;
        const ItemStackResponseEntry* rp = nullptr;
        for (size_t k = 0; k < resps.size(); ++k) {
            if (resps[k].RequestID == reqIds[i]) { rp = &resps[k]; break; }
        }
        if (!rp) {
            // 本服偶有「应答里 RequestID = -1」的情况：按目标槽唯一性兜底匹配
            //（同一批里每个目标槽只出现一次）。
            int32_t dummy = 0;
            for (size_t k = 0; k < resps.size(); ++k) {
                if (find_resp_stack_id(resps[k], dstContainer, (uint8_t)dstSlots[i], dummy)) {
                    rp = &resps[k];
                    break;
                }
            }
        }
        if (!rp) continue;
        if (outStatus) outStatus[i] = rp->Status;
        int32_t dstOut = 0, srcOut = 0;
        find_resp_stack_id(*rp, dstContainer, (uint8_t)dstSlots[i], dstOut);
        find_resp_stack_id(*rp, srcContainer, (uint8_t)srcSlots[i], srcOut);
        if (outDstStackId) outDstStackId[i] = dstOut;
        if (outSrcStackId) outSrcStackId[i] = srcOut;
        if (rp->Status == 0) ++okCount;
        // 每件只更新镜像账本，不逐件广播手持：整批结束后补一次就够。
        apply_item_stack_response_to_store(*rp, false);
        applied++;
    }
    // ★ 一批只重播一次手持 ★
    // 原实现每条应答都调 EngineResyncHeldItem()，27 件搬运会发 ~27 组
    // PlayerHotBar+MobEquipment（每件都带着「新 stack id」被判成有变化），
    // 全塞进发送缓冲里跟真正的物品包抢窗口。
    if (applied > 0) EngineResyncHeldItem();
    LOG(LOG_INFO, "[transferBatch] n=", (int)n, " ok=", okCount,
        " resps=", (int)resps.size(), " src=", (int)srcContainer,
        " dst=", (int)dstContainer);
    return nullptr;
}

// 改名 + 沉包：一次往返把物品「改名并落进背包空槽」。
// 原本是两次往返（① 铁砧改名 ② stashHotbar 的 12→12 Take），中间没有别的事；
// 现在把两条请求塞进同一个 ItemStackRequest(147)：
//   A: Take → Optional → Consume → Place 回原槽（同 RenameItemWithAnvilEx）；
//   B: Take 12/slot → 12/dstSlot，源 StackID = A 的 RequestID（沿用「request id 即
//      network id」这条已验证链路）。
// ⚠ Place 不能直接把落点改成 dstSlot：服务端对「created_output → 背包槽」一律回
//   50(FailedToValidateDstSlot)，落回原槽再挪一次才是它认可的链路。
// ⚠ 单包条数必须少（这里 2 条）；铁砧请求一次塞 26 条会让服务端不回包直接掉线。
char* NeoRenameStashAnvil(int32_t anvilX, int32_t anvilY, int32_t anvilZ,
                          int32_t slot, int32_t stackId, uint8_t count,
                          const char* name, int32_t dstSlot, int32_t timeoutMs,
                          int32_t* outStatus, int32_t* outDstStackId,
                          int32_t* outSrcStackId) {
    if (outStatus) *outStatus = -1;
    if (outDstStackId) *outDstStackId = 0;
    if (outSrcStackId) *outSrcStackId = 0;
    if (slot < 0 || slot > 35) return strdup_alloc("slot must be in 0 ~ 35");
    if (dstSlot < 9 || dstSlot > 35) return strdup_alloc("dst slot must be in 9 ~ 35");
    if (count < 1) return strdup_alloc("item count is zero");
    if (!name || name[0] == '\0') return strdup_alloc("rename name is empty");

    std::shared_ptr<ConnectInstance> conn = g_connection_snapshot();
    if (!conn) return strdup_alloc("{\"error\":\"not connected\"}");

    const BlockPos pos{ anvilX, anvilY, anvilZ };
    // 只走「复用已开窗口」这一条路（开窗的点击链路留在 Ex2/forge_finish 里，
    // 这里不碰：一次改名不该顺手把窗口重开一遍）。
    ContainerOpenInfo pre{};
    std::vector<SlotItem> preSlots;
    bool preContent = false;
    if (!BlockDataStore::GetContainerAt(pos, pre, preSlots, &preContent) ||
        pre.WindowID == BlockDataStore::kWindowPlayerInventory || !preContent || preSlots.empty()) {
        return strdup_alloc("no open anvil window");
    }

    ItemStackRequestEntry req;
    req.RequestID = next_item_request_id();

    StackRequestAction mv;
    mv.Type  = kSRTake;
    mv.Count = count;
    mv.Source.ContainerID      = kContHotbarAndInventory;
    mv.Source.Slot             = (uint8_t)slot;
    mv.Source.StackID          = stackId;
    mv.Destination.ContainerID = kContAnvilInput;
    mv.Destination.Slot        = 1;
    mv.Destination.StackID     = 0;
    req.Actions.push_back(mv);

    StackRequestAction opt;
    opt.Type              = kSROptional;
    opt.RecipeNetworkID   = 0;
    opt.FilterStringIndex = 0;
    req.Actions.push_back(opt);

    StackRequestAction consume;
    consume.Type               = kSRConsume;
    consume.Count              = count;
    consume.Source.ContainerID = kContAnvilInput;
    consume.Source.Slot        = 1;
    consume.Source.StackID     = req.RequestID;
    req.Actions.push_back(consume);

    StackRequestAction back;
    back.Type  = kSRPlace;
    back.Count = count;
    back.Source.ContainerID      = kContCreatedOutput;
    back.Source.Slot             = 0x32;
    back.Source.StackID          = req.RequestID;
    back.Destination.ContainerID = kContHotbarAndInventory;
    back.Destination.Slot        = (uint8_t)slot;      // 先落回原槽（服务端只认这条）
    back.Destination.StackID     = req.RequestID;
    req.Actions.push_back(back);

    req.CustomNames.push_back(std::string(name));
    req.Cause = 3;      // FilterCauseAnvilText

    // 请求 B：把刚落回原槽的物品挪进背包空格（= stashHotbar 的那条 Take）。
    // 源 StackID 用 A 的 request id —— 改名后的堆栈 network id 就是它。
    ItemStackRequestEntry req2;
    req2.RequestID = next_item_request_id();
    StackRequestAction mv2;
    mv2.Type  = kSRTake;
    mv2.Count = count;
    mv2.Source.ContainerID      = kContHotbarAndInventory;
    mv2.Source.Slot             = (uint8_t)slot;
    mv2.Source.StackID          = req.RequestID;
    mv2.Destination.ContainerID = kContHotbarAndInventory;
    mv2.Destination.Slot        = (uint8_t)dstSlot;
    mv2.Destination.StackID     = 0;
    req2.Actions.push_back(mv2);

    const int32_t idA = req.RequestID;
    const int32_t idB = req2.RequestID;
    std::vector<ItemStackRequestEntry> reqs;
    reqs.push_back(req);
    reqs.push_back(req2);
    std::vector<ItemStackResponseEntry> resps;
    std::string err;
    if (!run_item_stack_txn(conn.get(), reqs, resps, err, timeoutMs)) {
        return strdup_alloc(err);
    }
    if (resps.empty()) return strdup_alloc("empty item stack response");

    // 按 RequestID 认领两条回执（顺序不保证）。
    const ItemStackResponseEntry* rpA = nullptr;
    const ItemStackResponseEntry* rpB = nullptr;
    for (size_t k = 0; k < resps.size(); ++k) {
        if (resps[k].RequestID == idA) rpA = &resps[k];
        else if (resps[k].RequestID == idB) rpB = &resps[k];
    }
    if (!rpA && !rpB) return strdup_alloc("no matching item stack response");

    int32_t stA = rpA ? rpA->Status : -1;
    int32_t stB = rpB ? rpB->Status : -1;
    int32_t sidDst = 0, sidSrc = 0;
    if (rpB) find_resp_stack_id(*rpB, kContHotbarAndInventory, (uint8_t)dstSlot, sidDst);
    if (rpA) find_resp_stack_id(*rpA, kContHotbarAndInventory, (uint8_t)slot, sidSrc);
    if (outStatus) *outStatus = (stA != 0) ? stA : stB;
    if (outDstStackId) *outDstStackId = sidDst;
    if (outSrcStackId) *outSrcStackId = sidSrc;
    // 两条应答是同一件的两跳：都只更新账本，最后统一重播一次手持。
    if (rpA) apply_item_stack_response_to_store(*rpA, false);
    if (rpB) apply_item_stack_response_to_store(*rpB, false);
    EngineResyncHeldItem();
    LOG((stA == 0 && stB == 0) ? LOG_VERBOSE : LOG_INFO, "[renameStash] src=12/", slot,
        " stack=", stackId, " dst=12/", dstSlot, " stA=", (int)stA, " stB=", (int)stB,
        " sid=", sidDst, "/", sidSrc, " at=(", anvilX, ",", anvilY, ",", anvilZ, ")");
    return nullptr;
}

// 把一条响应的容器/槽明细写进日志。
// 失败时靠它判断服务端究竟把物品记到了哪个容器（例如 created_output 61 还是 60），
// 无需再让用户猜「物品现在在哪」。
static void log_resp_containers(const char* tag, const ItemStackResponseEntry& e) {
    // 逐槽拼串。原实现每个槽都调两次 fmt()（各返回一个 std::string 临时对象），
    // 批量搬运 27 件 × 2 条应答 × 每容器若干槽 = 上百次堆分配，纯属白烧。
    // 改为 thread_local 复用缓冲 + 栈上 snprintf：零分配。
    static thread_local std::string line;
    line.clear();
    line.reserve(64 + e.Containers.size() * 32);
    char buf[96];
    for (size_t i = 0; i < e.Containers.size(); i++) {
        const ItemStackResponseContainer& cont = e.Containers[i];
        const int n = std::snprintf(buf, sizeof(buf), " [cid=%u", (unsigned)cont.SlotType);
        if (n > 0) line.append(buf, (size_t)n < sizeof(buf) ? (size_t)n : sizeof(buf) - 1);
        for (size_t j = 0; j < cont.Slots.size(); j++) {
            const ItemStackResponseSlotInfo& si = cont.Slots[j];
            const int m = std::snprintf(buf, sizeof(buf), " slot=%u id=%d n=%u",
                                        (unsigned)si.Slot, (int)si.ItemStackID, (unsigned)si.Count);
            if (m > 0) line.append(buf, (size_t)m < sizeof(buf) ? (size_t)m : sizeof(buf) - 1);
        }
        line += " ]";
    }
    if (line.empty()) line = " (none)";
    LOG(LOG_INFO, "[itemTransfer] ", tag, " status=", (int)e.Status,
        " containers:", line);
}

// 合成类界面里「造」物品（注入自定义 NBT）
// ⚠ 不要写成「单请求 Take + Craft + Consume + Place」。
char* NeoEnchantViaScreen(uint8_t inputContainer, uint8_t inputSlot,
                          uint8_t invSlot, int32_t invStackId, uint8_t count,
                          const void* newItem, int32_t craftOutContainer,
                          int32_t timeoutMs, int32_t* outStatus,
                          int32_t* outInvStackId) {
    if (outStatus) *outStatus = -1;
    if (outInvStackId) *outInvStackId = 0;

    if (count == 0) return strdup_alloc("item count is zero");
    if (newItem == nullptr) return strdup_alloc("new item is required");

    std::shared_ptr<ConnectInstance> conn = g_connection_snapshot();
    if (!conn) return strdup_alloc("{\"error\":\"not connected\"}");

    const SlotItem& want          = *static_cast<const SlotItem*>(newItem);
    const uint8_t  outContainer   = static_cast<uint8_t>(craftOutContainer);

    const int32_t reqPut   = next_item_request_id();
    const int32_t reqCraft = next_item_request_id();
    const int32_t reqUndo  = next_item_request_id();

    // ① 背包槽 -> 界面输入槽
    ItemStackRequestEntry rPut;
    rPut.RequestID = reqPut;
    {
        StackRequestAction place;
        place.Type                    = kSRPlace;
        place.Count                   = count;
        place.Source.ContainerID      = kContHotbarAndInventory;
        place.Source.Slot             = invSlot;
        place.Source.StackID          = invStackId;
        place.Destination.ContainerID = inputContainer;
        place.Destination.Slot        = inputSlot;
        place.Destination.StackID     = 0;
        rPut.Actions.push_back(place);
    }

    // ② 上报自定义结果物品 + 消耗输入槽 + 取走结果
    ItemStackRequestEntry rCraft;
    rCraft.RequestID = reqCraft;
    {
        // 这是唯一能携带完整物品 NBT 的动作：服务端按上报的结果物品落进 created_output
        StackRequestAction craft;
        craft.Type = kSRCraftResults;
        craft.ResultItems.push_back(want);
        craft.TimesCrafted = 1;
        rCraft.Actions.push_back(craft);

        StackRequestAction consume;
        consume.Type               = kSRConsume;
        consume.Count              = count;
        consume.Source.ContainerID = inputContainer;
        consume.Source.Slot        = inputSlot;
        consume.Source.StackID     = reqPut;    // 跨请求链：rPut 搬进输入槽的堆栈
        rCraft.Actions.push_back(consume);

        StackRequestAction pickup;
        pickup.Type                    = kSRPlace;
        pickup.Count                   = count;
        pickup.Source.ContainerID      = outContainer;
        pickup.Source.Slot             = 0x32;
        pickup.Source.StackID          = reqCraft;   // 本请求造出来的结果堆栈
        pickup.Destination.ContainerID = kContHotbarAndInventory;
        pickup.Destination.Slot        = invSlot;
        pickup.Destination.StackID     = 0;
        rCraft.Actions.push_back(pickup);
    }

    // ③ 兜底：把输入槽的东西放回背包
    ItemStackRequestEntry rUndo;
    rUndo.RequestID = reqUndo;
    {
        StackRequestAction back;
        back.Type                    = kSRPlace;
        back.Count                   = count;
        back.Source.ContainerID      = inputContainer;
        back.Source.Slot             = inputSlot;
        back.Source.StackID          = reqPut;
        back.Destination.ContainerID = kContHotbarAndInventory;
        back.Destination.Slot        = invSlot;
        back.Destination.StackID     = 0;
        rUndo.Actions.push_back(back);
    }

    std::vector<ItemStackRequestEntry> reqs;
    reqs.push_back(rPut);
    reqs.push_back(rCraft);
    reqs.push_back(rUndo);

    std::vector<ItemStackResponseEntry> resps;
    std::string err;
    if (!run_item_stack_txn(conn.get(), reqs, resps, err, timeoutMs)) {
        return strdup_alloc(err);
    }
    if (resps.size() < 3 ||
        resps[0].RequestID != reqPut ||
        resps[1].RequestID != reqCraft ||
        resps[2].RequestID != reqUndo) {
        return strdup_alloc(fmt("no item stack response matched the request ids (got %d responses)",
                                (int)resps.size()));
    }

    log_resp_containers("rPut", resps[0]);
    log_resp_containers("rCraft", resps[1]);
    log_resp_containers("rUndo", resps[2]);

    // 三条响应的 status 全部回填进镜像：即使失败，服务端也可能同步过某几格
    // （三条属于同一次附魔事务，逐条广播手持是浪费，末尾统一补一次）
    apply_item_stack_response_to_store(resps[0], false);
    apply_item_stack_response_to_store(resps[1], false);
    apply_item_stack_response_to_store(resps[2], false);
    EngineResyncHeldItem();

    // 背包槽的当前 stack id（失败时也要给出：rUndo 搬回来的堆栈 id 变了，
    // 插件下次靠它把物品搬回箱子；否则会拿着过期 id 报 status=49）
    int32_t newInvStack = 0;
    if (!find_resp_stack_id(resps[2], kContHotbarAndInventory, invSlot, newInvStack) ||
        newInvStack == 0) {
        if (!find_resp_stack_id(resps[1], kContHotbarAndInventory, invSlot, newInvStack) ||
            newInvStack == 0) {
            find_resp_stack_id(resps[0], kContHotbarAndInventory, invSlot, newInvStack);
        }
    }

    if (resps[0].Status != 0) {
        if (outStatus) *outStatus = resps[0].Status;
        if (outInvStackId && newInvStack != 0) *outInvStackId = newInvStack;
        // 铁砧输入槽可能不是 (0,1)：上游用 1，本服务端若拒绝就补试槽 0。
        // 只递归一层（inputSlot == 0 时不会再进这个分支）。
        if (inputContainer == 0 && inputSlot != 0) {
            LOG(LOG_WARN, "[enchantViaScreen] put into anvil slot ", (int)inputSlot,
                " rejected (status=", (int)resps[0].Status, "), retry slot 0");
            return NeoEnchantViaScreen(inputContainer, 0, invSlot,
                                       (newInvStack != 0) ? newInvStack : invStackId,
                                       count, newItem, craftOutContainer, timeoutMs,
                                       outStatus, outInvStackId);
        }
        return nullptr;   // 已送达：status 由调用方读（与既有契约一致）
    }
    if (resps[1].Status != 0) {
        if (outStatus) *outStatus = resps[1].Status;
        // rUndo 成功时物品已回背包（其新 stack id 就是 rUndo 的 request id）
        if (outInvStackId) *outInvStackId = (resps[2].Status == 0) ? newInvStack : 0;

        // created_output 容器号在网易端有 60/61 两种可能（1.20.10 为 61，Bedrock 为 60）。
        // 61 被拒时自动补试 60（只一步，60 再失败就往下走 optional 探针）。
        if (craftOutContainer == 61) {
            LOG(LOG_WARN, "[enchantViaScreen] craftOut=61 rejected (status=",
                (int)resps[1].Status, "), retry craftOut=60");
            return NeoEnchantViaScreen(inputContainer, inputSlot, invSlot,
                                       (resps[2].Status == 0 && newInvStack != 0) ? newInvStack : invStackId,
                                       count, newItem, 60, timeoutMs,
                                       outStatus, outInvStackId);
        }

        // ---- 诊断探针：同一个输入槽改发「原版铁砧改名」（CraftRecipeOptional）----
        const int32_t pPut   = next_item_request_id();
        const int32_t pCraft = next_item_request_id();
        const int32_t pUndo  = next_item_request_id();

        ItemStackRequestEntry qPut;
        qPut.RequestID = pPut;
        {
            StackRequestAction place;
            place.Type                    = kSRPlace;
            place.Count                   = count;
            place.Source.ContainerID      = kContHotbarAndInventory;
            place.Source.Slot             = invSlot;
            place.Source.StackID          = (resps[2].Status == 0 && newInvStack != 0) ? newInvStack : invStackId;
            place.Destination.ContainerID = inputContainer;
            place.Destination.Slot        = inputSlot;
            qPut.Actions.push_back(place);
        }
        ItemStackRequestEntry qCraft;
        qCraft.RequestID = pCraft;
        qCraft.CustomNames.push_back("");   // 过滤串下标 0 -> 空名字（不改显示名）
        qCraft.Cause = 3;                   // FilterCauseAnvilText
        {
            StackRequestAction opt;
            opt.Type             = kSROptional;
            opt.RecipeNetworkID  = 0;
            opt.FilterStringIndex = 0;
            qCraft.Actions.push_back(opt);

            StackRequestAction consume;
            consume.Type               = kSRConsume;
            consume.Count              = count;
            consume.Source.ContainerID = inputContainer;
            consume.Source.Slot        = inputSlot;
            consume.Source.StackID     = pPut;
            qCraft.Actions.push_back(consume);

            StackRequestAction pickup;
            pickup.Type                    = kSRPlace;
            pickup.Count                   = count;
            pickup.Source.ContainerID      = outContainer;
            pickup.Source.Slot             = 0x32;
            pickup.Source.StackID          = pCraft;
            pickup.Destination.ContainerID = kContHotbarAndInventory;
            pickup.Destination.Slot        = invSlot;
            qCraft.Actions.push_back(pickup);
        }
        ItemStackRequestEntry qUndo;
        qUndo.RequestID = pUndo;
        {
            StackRequestAction back;
            back.Type                    = kSRPlace;
            back.Count                   = count;
            back.Source.ContainerID      = inputContainer;
            back.Source.Slot             = inputSlot;
            back.Source.StackID          = pPut;
            back.Destination.ContainerID = kContHotbarAndInventory;
            back.Destination.Slot        = invSlot;
            qUndo.Actions.push_back(back);
        }

        std::vector<ItemStackRequestEntry> qreqs;
        qreqs.push_back(qPut);
        qreqs.push_back(qCraft);
        qreqs.push_back(qUndo);
        std::vector<ItemStackResponseEntry> qresps;
        std::string qerr;
        if (run_item_stack_txn(conn.get(), qreqs, qresps, qerr, timeoutMs) &&
            qresps.size() >= 3 &&
            qresps[0].RequestID == pPut &&
            qresps[1].RequestID == pCraft &&
            qresps[2].RequestID == pUndo) {
            LOG(LOG_INFO, "[enchantViaScreen] optional-probe put=", (int)qresps[0].Status,
                " craft=", (int)qresps[1].Status, " undo=", (int)qresps[2].Status,
                " (put/craft/undo 全 0 = 本界面只接受改名，不接受自定义结果物品)");
            log_resp_containers("pPut", qresps[0]);
            log_resp_containers("pCraft", qresps[1]);
            log_resp_containers("pUndo", qresps[2]);
            apply_item_stack_response_to_store(qresps[0], false);
            apply_item_stack_response_to_store(qresps[1], false);
            apply_item_stack_response_to_store(qresps[2], false);
            EngineResyncHeldItem();
            int32_t pInvStack = 0;
            if (find_resp_stack_id(qresps[1], kContHotbarAndInventory, invSlot, pInvStack) &&
                pInvStack != 0) {
                if (outInvStackId) *outInvStackId = pInvStack;
            }
        } else {
            LOG(LOG_WARN, "[enchantViaScreen] optional-probe failed: ",
                qerr.empty() ? std::string("response id mismatch") : qerr);
        }
        return nullptr;
    }

    if (outStatus) *outStatus = 0;
    if (outInvStackId) *outInvStackId = (newInvStack != 0) ? newInvStack : reqCraft;
    return nullptr;
}

static void force_clear_hotbar_slot(ConnectInstance* conn, uint8_t slot) {
    (void)conn;
    // 0~8 走 slot.hotbar，9~35 走 slot.inventory（编号减 9）。
    std::string cmd;
    if (slot < 9) {
        cmd = fmt("replaceitem entity @s slot.hotbar %u air", (unsigned)slot);
    } else {
        cmd = fmt("replaceitem entity @s slot.inventory %u air", (unsigned)(slot - 9));
    }
    send_command_need_response(cmd.c_str(), "", CommandOriginType::Player);
}

// 背包镜像同步：把响应里「hotbar 容器」的各格结果落到 BlockDataStore。
// 0 = 该格已空（正常卸货结果）；非 0 = 服务端说该格有东西但我们期待是空的 ⇒ 不变量被破坏。
static bool apply_hotbar_response(const ItemStackResponseEntry& e, std::string& err) {
    for (size_t i = 0; i < e.Containers.size(); i++) {
        const ItemStackResponseContainer& cont = e.Containers[i];
        if (cont.SlotType != kContHotbar) continue;
        for (size_t j = 0; j < cont.Slots.size(); j++) {
            const ItemStackResponseSlotInfo& si = cont.Slots[j];
            if (si.ItemStackID == 0) {
                BlockDataStore::SetSlot(0, si.Slot, SlotItem{});
            } else {
                err = "client and server out of sync in maintained info (want drop item, but get item)";
                return false;
            }
        }
    }
    return true;
}

// 与 neomega C API 的返回契约一致：成功返回 nullptr，失败返回**错误字符串**（调用方 free）。
char* UseHotbarItem(GoUint8 slotID) {
    if (slotID > 8) return strdup_alloc("should be only in 0 ~ 8");

    std::shared_ptr<ConnectInstance> conn = g_connection_snapshot();
    if (!conn) return strdup_alloc("{\"error\":\"not connected\"}");

    SlotItem item{};
    if (!inventory_slot_copy(slotID, item) || item.IsAir()) return strdup_alloc("slot is empty");

    // ① 先切服务端侧选中槽（neomega UseHotBarItem -> ensureHotBar）
    send_select_hotbar(conn.get(), slotID);

    // ② click_air 事务：携带真实 held_item。
    InventoryTransaction it;
    it.ActionType = kInvTxClickAir;
    it.HotbarSlot = slotID;
    it.HeldItem   = item;
    it.BlockFace  = 255;
    it.ClientPrediction = 0;
    conn->WritePacket(it);
    return nullptr;
}

// 卸货（正式路径 = ItemStackRequest 的 drop action）。err 输出失败原因。
// 为什么必须有这条通道：3 条 ItemStackRequest 跑完后，镜像那一格会被
static bool drop_item_from_hotbar_impl(ConnectInstance* conn, uint8_t slot, std::string& err,
                                      int32_t overrideStackId = 0,
                                      uint8_t overrideCount = 0) {
    if (slot > 8) { err = "should be only in 0 ~ 8"; return false; }
    if (!conn) { err = "not connected"; return false; }
    if (overrideCount == 0) overrideCount = 1;

    SlotItem item{};
    int32_t dropStackId = 0;
    uint8_t dropCount   = 0;
    if (overrideStackId != 0) {
        // 镜像不可信：身份只用来填 Source.ContainerID / Slot，stack id 与数量由调用方给定。
        const bool haveMirror = inventory_slot_copy(slot, item);
        if (!haveMirror) item = SlotItem{};
        dropStackId = overrideStackId;
        dropCount   = overrideCount;
    } else {
        // neomega 的判据是 `!found || StackNetworkID == 0`（0 = 该格无「物品堆栈实例」）
        if (!inventory_slot_copy(slot, item) || item.IsAir() ||
            !item.HasStackID || item.StackID == 0) {
            err = "item on specific inventory slot not found";
            return false;
        }
        dropStackId = item.StackID;
        dropCount   = static_cast<uint8_t>(item.Count > 255 ? 255 : item.Count);
    }

    send_select_hotbar(conn, slot);

    const int32_t reqID = next_item_request_id();

    ItemStackRequestEntry req;
    req.RequestID = reqID;
    StackRequestAction act;
    act.Type   = kSRDrop;
    act.Count  = dropCount;
    act.Source.ContainerID = kContHotbar;     // neomega 用 ContainerHotBar(28)
    act.Source.Slot        = slot;
    act.Source.StackID     = dropStackId;
    act.Randomly           = false;
    req.Actions.push_back(act);

    std::vector<ItemStackRequestEntry> reqs;
    reqs.push_back(req);

    std::vector<ItemStackResponseEntry> resps;
    if (!run_item_stack_txn(conn, reqs, resps, err, 3000)) return false;

    if (resps.empty() || resps[0].RequestID != reqID) {
        force_clear_hotbar_slot(conn, slot);
        err = "client and server out of sync in maintained info (drop item)";
        return false;
    }
    // 上游没查 status：请求被服务端拒绝时 Containers 为空，循环会「无事发生」地返回成功。
    // 这里显式判掉，避免把「服务端拒绝」报成成功。
    if (resps[0].Status != 0) {
        err = "server rejected item stack request (status=error)";
        return false;
    }
    return apply_hotbar_response(resps[0], err);
}

void DropItemFromHotBar(GoUint8 hotbarSlot) {
    // C API 契约是 void（neomega 同名导出的返回值也被 c_api 丢弃），
    // 失败原因只能落到日志；调用方若要失败可见，应改走 RenameItemWithAnvil 那种带返回值的入口。
    std::string err;
    if (!drop_item_from_hotbar_impl(g_connection_snapshot().get(), hotbarSlot, err)) {
        LOG(LOG_WARN, "[NeoLib] DropItemFromHotBar(", (int)hotbarSlot, "): ", err);
    }
}

// 铁砧改名：neomega c_api RenameItemWithAnvil = UseAnvil(...) + DropItemFromHotBar(...)
//   UseAnvil 本体（bot_action.go:514）：
// （完整说明见 _comment_backup 同名文件）
char* RenameItemWithAnvil(GoInt anvilPosX, GoInt anvilPosY, GoInt anvilPosZ,
                          GoUint32 blockNEMCRID, GoUint8 hotbarSlot, char* newName) {
    // neomega C API 语义：改完名就把物品丢到地上（调用方自己去捡）。
    return RenameItemWithAnvilEx(anvilPosX, anvilPosY, anvilPosZ, blockNEMCRID,
                                 hotbarSlot, newName, 1);
}

char* RenameItemWithAnvilEx(GoInt anvilPosX, GoInt anvilPosY, GoInt anvilPosZ,
                            GoUint32 blockNEMCRID, GoUint8 hotbarSlot, char* newName,
                            GoUint8 dropItem) {
    return RenameItemWithAnvilEx2(anvilPosX, anvilPosY, anvilPosZ, blockNEMCRID,
                                  hotbarSlot, newName, dropItem, 0, 0);
}

char* RenameItemWithAnvilEx2(GoInt anvilPosX, GoInt anvilPosY, GoInt anvilPosZ,
                             GoUint32 blockNEMCRID, GoUint8 hotbarSlot, char* newName,
                             GoUint8 dropItem, GoInt32 expectedStackId,
                             GoUint8 expectedCount) {
    const std::string name = newName ? newName : "";

    // 0~8 = 快捷栏，9~35 = 背包（hotbar_and_inventory 容器统一编号 0..35）。
    if (hotbarSlot > 35) return strdup_alloc("slot must be in 0 ~ 35");

    // ★ 铁砧窗口开着期间的「可信背包快照」★
    // 复用窗口时 window 0 的镜像会被铁砧自己的容器内容覆盖成空气，只有点击前
    // （或全新开窗时那份重发的背包）才是可信的。见下面复用处的大段说明。
    // 只被插件那条锻造线程串行调用，不需要加锁。
    static std::vector<SlotItem> s_snapInv;
    static uint8_t  s_snapWin = 0;
    static bool     s_snapValid = false;
    static int32_t  s_snapX = 0, s_snapY = 0, s_snapZ = 0;
    // 改名成功后把这一格的新 stack id 写回快照，供后续复用窗口时读取。
    auto snapSet = [](uint8_t slot, const SlotItem& v) {
        if (!s_snapValid) return;
        if (static_cast<size_t>(slot) >= s_snapInv.size()) return;
        s_snapInv[slot] = v;
    };

    std::shared_ptr<ConnectInstance> conn = g_connection_snapshot();
    if (!conn) return strdup_alloc("{\"error\":\"not connected\"}");
    ConnectInstance* c = conn.get();

    // 入口先读一次该格，但这**不能作为判死依据**：开砧前后的窗口切换会让
    // window 0 镜像短暂为空（实测「开完砧读该格是空」），真正的权威值要等
    // 开砧后服务端重发背包。这里只做记录，拿不到就等后面的刷新。
    SlotItem item{};
    if (!inventory_slot_copy(hotbarSlot, item) || item.IsAir() ||
        item.HasStackID == false || item.StackID == 0) {
        item = SlotItem{};      // 入口无效就清空，等开砧后的刷新填进来
    }

    const BlockPos pos{ (int32_t)anvilPosX, (int32_t)anvilPosY, (int32_t)anvilPosZ };
    // ---- ①-a 被点方块的 runtime id ----
    // 顺序即重试顺序，谁最可能一次点开就排前面：
    //   1) 本地子区块缓存里该坐标**真实方块**的 hash —— 这就是服务端认的那一个；
    //   2) 调用方按名字给的 runtime id（可能是无朝向的默认状态，未必等于实际状态）；
    //   3) 注册表里 minecraft:anvil 的全部状态。
    // 旧顺序把 2) 排第一：带朝向的铁砧第一次点击必然 hash 不符，白等 300ms 再换，
    // 表现就是「每件物品都多一轮点击 + 一次超时等待」。
    std::vector<uint32_t> hashCandidates;
    bool cacheHashOk = false;
    {
        uint32_t cachedHash = 0;
        std::string cachedName, cachedStates;
        if (SubChunkClient::TryGetCachedBlockHash(pos.x, pos.y, pos.z, cachedHash,
                                                  cachedName, cachedStates)) {
            LOG(LOG_VERBOSE, "[anvil] cached block at (", pos.x, ",", pos.y, ",", pos.z,
                ") hash=", cachedHash, " name=", cachedName, " states=", cachedStates);
            if (cachedHash != 0) {
                hashCandidates.push_back(cachedHash);
                cacheHashOk = true;
            }
        }
    }
    // ★ 缓存里该坐标的真实 hash 存在时，只用它 ★
    // 以前无条件把「调用方给的 id」和「注册表里 anvil 的全部状态」都追加进来：
    // 开窗失败时会对 4 个 hash × 9 个手持槽连点几十次（实测日志里 12 行
    // "attempt ... opened=0"）。那 12 次点击对「铁砧悬空掉了」这种情况一次也
    // 救不回来，纯粹是空发包。缓存 hash 就是服务端认的那一个，多试无益。
    if (!cacheHashOk) {
        if (blockNEMCRID > 0 && blockNEMCRID <= 0xFFFFFFFFu) {
            const uint32_t rid = static_cast<uint32_t>(blockNEMCRID);
            if (std::find(hashCandidates.begin(), hashCandidates.end(), rid) ==
                hashCandidates.end()) {
                hashCandidates.push_back(rid);
            }
        }
        {
            std::vector<uint32_t> all;
            SubChunkClient::CollectHashesByName("minecraft:anvil", all);
            for (size_t i = 0; i < all.size(); ++i) {
                if (std::find(hashCandidates.begin(), hashCandidates.end(), all[i]) ==
                    hashCandidates.end()) {
                    hashCandidates.push_back(all[i]);
                }
            }
        }
    }
    if (hashCandidates.empty()) hashCandidates.push_back(0);

    // ---- ①-b 点击时的手持槽：必须切到**确定空手**的快捷栏槽 ----
    std::vector<SlotItem> invSnapshot;
    const bool haveInv = BlockDataStore::GetInventory(invSnapshot) && !invSnapshot.empty();
    std::vector<uint8_t> verifiedEmpty, maybeEmpty;
    if (haveInv) {
        for (uint8_t s = 0; s < 9 && static_cast<size_t>(s) < invSnapshot.size(); ++s) {
            const SlotItem& si = invSnapshot[s];
            if (!si.IsAir()) continue;
            if (si.HasStackID && si.StackID != 0) maybeEmpty.push_back(s);
            else verifiedEmpty.push_back(s);
        }
    }
    // ★ 点击必须携带「该槽在镜像里的真实物品」★
    // 以前所有候选槽都按 SlotItem{}（空气）发：服务端拿它和自己记录的该槽内容
    // 逐字段比对（NetworkID/Count/StackID/Meta/Extra），对不上就把整条事务当成
    // 「客户端与服务端不同步」静默丢弃（日志里只剩 attempt ... opened=0）。
    // 现在一律用镜像里该槽的真实 SlotItem；槽本身的选中状态由服务端确认。
    struct HeldAttempt { uint8_t slot; SlotItem item; };
    std::vector<HeldAttempt> heldAttempts;
    std::vector<uint8_t> attemptedSlots;
    auto realHeld = [&invSnapshot, haveInv](uint8_t s) -> SlotItem {
        if (haveInv && static_cast<size_t>(s) < invSnapshot.size()) return invSnapshot[s];
        return SlotItem{};
    };
    auto pushHeldAttempt = [&attemptedSlots, &heldAttempts](uint8_t s, const SlotItem& held) {
        if (std::find(attemptedSlots.begin(), attemptedSlots.end(), s) != attemptedSlots.end()) return;
        attemptedSlots.push_back(s);
        heldAttempts.push_back(HeldAttempt{ s, held });
    };
    for (size_t i = 0; i < verifiedEmpty.size(); ++i)
        pushHeldAttempt(verifiedEmpty[i], realHeld(verifiedEmpty[i]));
    for (size_t i = 0; i < maybeEmpty.size(); ++i)
        pushHeldAttempt(maybeEmpty[i], realHeld(maybeEmpty[i]));
    for (uint8_t s = 0; s < 9; ++s) pushHeldAttempt(s, realHeld(s));
    // ★ 首选「服务端当前真实选中槽 + 该槽真实手持物品」★
    // 服务端只认「你现在手上拿的那件」：把选中槽排到最前、并带上它的真实内容，
    // 这一击就和玩家自己右键开铁砧完全等价，不需要先伪造空手。
    // 护栏：要改名的物品所在槽不能拿来点击 —— 服务端会把那次点击当成
    // 「使用物品」，实测该件物品会在开砧后的背包重发里消失。
    {
        const int serverSel = EngineServerSelectedSlot();
        const int confirmed = EngineConfirmedSelectedSlot();
        // ★ 优先用「服务端回执确认过的选中槽」★
        // serverSel 是本地账本（我们刚发完 setHeldItem 就更新），确认回执 48 晚几十
        // 毫秒才到。拿本地账本当首选槽时，服务端那边其实还停在上一个槽，于是
        // 「PlayerHotBar(新槽) + 立刻点击」按旧槽处理，这一击被静默丢弃
        // （实测每件物品都白点 1~2 次，各 160~300ms）。
        int lead = -1;
        if (confirmed >= 0 && confirmed <= 8 && confirmed != hotbarSlot) {
            lead = confirmed;
        } else if (serverSel >= 0 && serverSel <= 8 && serverSel != hotbarSlot) {
            lead = serverSel;
        }
        if (lead >= 0) {
            std::vector<HeldAttempt> reordered;
            reordered.push_back(HeldAttempt{ (uint8_t)lead, realHeld((uint8_t)lead) });
            for (size_t i = 0; i < heldAttempts.size(); ++i) {
                if (heldAttempts[i].slot != (uint8_t)lead) reordered.push_back(heldAttempts[i]);
            }
            heldAttempts.swap(reordered);
        }
    }
    // ★ 手持槽最多试 2 个 ★
    // 9 个槽全试的意义不大：第一次点不开多半是「铁砧位置/站位不对」，换槽救不回来；
    // 只保留 1 个主选 + 1 个备选（镜像滞后导致首选槽被判有物品时用得上）。
    if (heldAttempts.size() > 2) heldAttempts.resize(2);

    LOG(LOG_VERBOSE, "[anvil] pos=(", pos.x, ",", pos.y, ",", pos.z,
        ") hashes=", (int)hashCandidates.size(),
        " verifiedEmpty=", (int)verifiedEmpty.size(),
        " maybeEmpty=", (int)maybeEmpty.size(),
        " heldTries=", (int)heldAttempts.size(), " invKnown=", haveInv ? 1 : 0);

    // 点击链需要 ClientInstance：PlayerAuthInput 提交与存活判定都靠它。
    // 租约必须与「拿到指针」同一步完成，否则跨线程可能踩到已析构的实例。
    ClientInstance::Lease ciLease;
    ClientInstance* ci = g_client_instance;
    if (ci && ci->getLocalPlayer()) {
        ciLease = ci->acquireLease();
        if (!ciLease) ci = nullptr;
    } else {
        ci = nullptr;
    }

    // 点击包里必须带**服务端确认过的真实玩家坐标**：沿用零值会让服务端判
    // 「位置不符」把整条事务静默丢弃（engine_container.cpp openContainer 同款）。
    Vec3 clickPlayerPos{};
    if (ci) {
        LocalPlayer* lpForClick = ci->getLocalPlayer();
        if (lpForClick) {
            const LocalPlayerSnapshot snapForClick = lpForClick->GetSnapshot();
            if (snapForClick.positionAvailable) clickPlayerPos = snapForClick.position;
        }
    }

    // ---- ① 打开铁砧窗口（最多 3 次尝试，每次等最多 1.5s）----
    std::vector<SlotItem> anvilSlots;
    bool anvilReady = false;
    bool anvilReused = false;   // true = 直接复用已开窗口（不会有新的背包重发）
    uint8_t reuseWinId = 0;
    // 窗口已开（上一件刚改完名）就直接复用：重复点击会把窗口关掉、每件多花 ~0.3s。
    // ⚠ 复用时不能读玩家背包镜像 ⚠ 铁砧输入/输出槽在协议里映射到容器 0 的槽 1 / 50，
    //   窗口开着时服务端推来的内容会把 window 0 镜像覆盖成空气。实测：27 件里每波第 1 件
    //   （全新开砧）成功、第 2 件起全报 "item on specific inventory slot not found"。
    // 解法：开窗时把点击前的干净背包存成快照 s_snapInv，复用期间只信它；每成功改名一件，
    //   用回执里的 stack id 更新快照那一格 —— 既保住复用的速度，又不再被窗口内容骗。
    ContainerOpenInfo pre{};
    std::vector<SlotItem> preSlots;
    bool preContent = false;
    if (BlockDataStore::GetContainerAt(pos, pre, preSlots, &preContent) &&
        pre.WindowID != 0 && preContent && !preSlots.empty()) {
        // ★ 复用条件 ★
        //   a) 快照里有这一格的权威 stack id（镜像健康时走这条）；或
        //   b) 插件直接把 stack id 传下来了（expectedStackId != 0）——这条与镜像
        //      无关，/tp 之后镜像全空也照样能复用。
        // 两者都不满足才关窗重开（宁可慢一件，也不要拿空气去发请求丢掉 NBT）。
        const bool snapHasSlot =
            s_snapValid && s_snapWin == (uint8_t)pre.WindowID &&
            s_snapX == pos.x && s_snapY == pos.y && s_snapZ == pos.z &&
            static_cast<size_t>(hotbarSlot) < s_snapInv.size() &&
            !s_snapInv[hotbarSlot].IsAir() && s_snapInv[hotbarSlot].HasStackID &&
            s_snapInv[hotbarSlot].StackID != 0;
        const bool pluginHasSlot = (expectedStackId != 0);
        if (snapHasSlot || pluginHasSlot) {
            anvilSlots = preSlots;
            anvilReady = true;
            anvilReused = true;
            reuseWinId = (uint8_t)pre.WindowID;
            LOG(LOG_VERBOSE, "[anvil] reuse already-open window=", (int)pre.WindowID,
                " slots=", (int)preSlots.size(), " snap=", snapHasSlot ? 1 : 0,
                " plugin=", pluginHasSlot ? 1 : 0,
                " pluginStack=", (int)expectedStackId);
        } else {
            LOG(LOG_INFO, "[anvil] reuse skipped: no stack id for slot ", (int)hotbarSlot,
                " (valid=", s_snapValid ? 1 : 0, " snapWin=", (int)s_snapWin,
                " win=", (int)pre.WindowID, " slots=", (int)s_snapInv.size(), ")");
            s_snapValid = false;        // 旧快照作废，重开后会重新抓
            s_snapInv.clear();
        }
    }
    // ★ 全新开窗：开窗成功后的这份背包才是可信快照 ★
    // 不能在点击前抓：铁砧阶段开始前插件刚做过 /tp（ensure_near），传送会让本地
    // 背包镜像整片变空气（实测每次进函数 `verifiedEmpty=8`，而插件那边 8 把剑都
    // 落好槽了）。真正的权威内容是 ContainerOpen 附带的那次背包重发，所以快照
    // 在下面的「开窗后重读该格」之后再抓。
    // 开砧会让服务端重发玩家背包（/enchant 的 NBT 与新的 stack id 都靠这一包）。
    // 记下点击前的版本号，开窗后据此判断「重发包是否已到」。
    const uint64_t invVerBeforeClick = BlockDataStore::InventoryVersion();
    // 点击前先把本客户端还开着的容器窗口全部关掉：服务端只要认为玩家还在容器里，
    // 复用了上面那个已开窗口时**不能**关窗，否则把要用的窗口关掉了。
    if (!anvilReady) {
        std::vector<ContainerOpenInfo> openWindows;
        BlockDataStore::ListOpenWindows(openWindows);
        bool closedAny = false;
        for (size_t i = 0; i < openWindows.size(); ++i) {
            if (openWindows[i].WindowID == BlockDataStore::kWindowPlayerInventory) continue;   // 0 = 玩家自身背包
            ContainerClose cc;
            cc.WindowID      = (uint8_t)openWindows[i].WindowID;
            cc.ContainerType = (uint8_t)openWindows[i].WindowType;
            cc.ServerSide    = false;
            c->WritePacket(cc);
            BlockDataStore::RemoveWindow(cc.WindowID);
            closedAny = true;
        }
        BlockDataStore::ForgetContainerAt(pos);
        // 关窗包与点击包按发送顺序到达即可，不再插固定间隔。
        (void)closedAny;
    }
    for (size_t h = 0; h < heldAttempts.size() && !anvilReady; ++h) {
        const uint8_t clickSlot = heldAttempts[h].slot;
        const SlotItem  clickHeld = heldAttempts[h].item;
        // 服务端已经选中这个槽时**不再发 PlayerHotBar**：多发的选槽包会和点击
        // 同帧到达，服务端按旧槽处理事务，反而把这一击丢掉。手持内容仍按镜像
        // 的真实物品携带（InventoryTransaction.HeldItem 必须与服务端一致）。
        if (clickSlot != (uint8_t)EngineServerSelectedSlot()) {
            PlayerHotBar hb;
            hb.SelectedSlot = clickSlot;
            hb.WindowID     = 0;
            hb.SelectSlot   = true;
            c->WritePacket(hb);
        }
        // 选槽与点击同批按序发出（RELIABLE_ORDERED），不需要固定间隔。

        for (size_t a = 0; a < hashCandidates.size() && !anvilReady; ++a) {
            // 换槽重试只试最优 hash：此时大概率是槽位猜错而不是 hash 错。
            if (h > 0 && a > 0) break;
            // 每次点击前刷新玩家坐标：两次尝试之间服务端可能已下发 CorrectPlayerMovePrediction，
            // 沿用旧坐标会让这次点击被判「位置不符」并静默丢弃。
            if (ci) {
                LocalPlayer* lpClick = ci->getLocalPlayer();
                if (lpClick) {
                    const LocalPlayerSnapshot snapClick = lpClick->GetSnapshot();
                    if (snapClick.positionAvailable) clickPlayerPos = snapClick.position;
                }
            }
            {
                InventoryTransaction it;
                it.ActionType      = kInvTxClickBlock;
                it.BlockPosition   = pos;
                it.BlockFace       = 0;                 // 与 openContainer 一致：参考实现固定 0
                it.HotbarSlot      = clickSlot;         // 必须与刚发的 PlayerHotBar 同槽
                it.HeldItem        = clickHeld;         // 与 PlayerHotBar 同槽的真实内容（空手槽=空气）
                it.BlockRuntimeID  = static_cast<int32_t>(hashCandidates[a]);
                it.PlayerPosition  = clickPlayerPos;
                it.WorldPosition   = Vec3{ (float)pos.x + 0.5f, (float)pos.y + 0.5f,
                                          (float)pos.z + 0.5f };
                LOG(LOG_VERBOSE, "[anvil] click heldSlot=", (int)clickSlot,
                    " heldNet=", clickHeld.NetworkID, " heldCnt=", (int)clickHeld.Count,
                    " heldStack=", clickHeld.StackID,
                    " (", (int)(h + 1), "/", (int)heldAttempts.size(), ") hashIdx=",
                    (int)(a + 1), "/", (int)hashCandidates.size(),
                    " runtimeID=", hashCandidates[a],
                    " block=(", pos.x, ",", pos.y, ",", pos.z, ")",
                    " player=(", clickPlayerPos.x, ",", clickPlayerPos.y, ",",
                    clickPlayerPos.z, ")");
                c->WritePacket(it);
            }
            // 点击必须由 PlayerAuthInput 提交给服务端，且连发两次：只发 InventoryTransaction
            // 会被网易服务端静默丢弃（engine_container.cpp 的 click_block 同款结论）。
            // 连发两次是协议要求，两次之间不需要间隔。
            if (ci) ci->updateLocalPlayerStateOnServer();
            if (ci) ci->updateLocalPlayerStateOnServer();

            // 等 ContainerOpen + InventoryContent 到达：首选槽最多等 300ms，换槽重试 160ms。
            // ★ 事件唤醒，不再 20ms 轮询 ★（理由见 engine_container 的 openContainer）
            const int maxWait = (h == 0) ? 300 : 160;
            ContainerOpenInfo info{};
            std::vector<SlotItem> slots;
            if (BlockDataStore::WaitContainerAt(pos, info, slots, maxWait, true) &&
                info.WindowID != 0) {
                // 排除「窗口 0（玩家背包）」被误当成铁砧。
                anvilSlots = slots;
                anvilReady = true;
                // 快照认这个窗口号：之后同一窗口复用才敢用它
                s_snapWin   = (uint8_t)info.WindowID;
                s_snapX = pos.x; s_snapY = pos.y; s_snapZ = pos.z;
            }
            LOG(LOG_VERBOSE, "[anvil] attempt heldSlot=", (int)clickSlot,
                " hashIdx=", (int)(a + 1), " opened=", anvilReady);
        }
    }
    if (!anvilReady) return strdup_alloc("use anvil err: cannot open anvil container");

    // ★ 铁砧窗口打开后必须重新读该格 ★
    // 上面入口读到的 item 是**点击铁砧之前**的快照，那时 /enchant 的 NBT 与新
    // stack id 还没被服务端推下来（本服只在开窗时随 InventoryContent 到达）。
    // 用旧快照做 put/rename，服务端就按无附魔版本回填 —— 实测「回读附魔 0 条」。
    //
    // 铁砧窗口打开时服务端会重发玩家背包，但这一包**常常晚到几十毫秒**，
    // 单次读取经常抢在它前面（日志里时有时无的 refreshed 行就是这么来的）。
    // 这里改成「等一次背包版本变化再读」，拿不到再退回入口快照。
    {
        bool refreshed = false;
        if (!anvilReused) {
            uint64_t ver = invVerBeforeClick;
            for (int t = 0; t < 5; ++t) {
                uint64_t nv = BlockDataStore::WaitInventoryChange(ver, 140);
                if (nv == ver) break;          // 没有新包了，别空等
                ver = nv;
                SlotItem fresh{};
                if (inventory_slot_copy(hotbarSlot, fresh) && !fresh.IsAir() &&
                    fresh.HasStackID && fresh.StackID != 0) {
                    item = fresh;
                    refreshed = true;
                    LOG(LOG_VERBOSE, "[anvil] refreshed slot=", (int)hotbarSlot,
                        " stack=", item.StackID, " count=", (int)item.Count,
                        " after anvil open (ver=", (long long)ver, ")");
                    break;
                }
            }
        }
        if (!refreshed) {
            // 复用窗口（不会再有重发包）或等待失败：用当前镜像兜一次。
            SlotItem fresh{};
            if (inventory_slot_copy(hotbarSlot, fresh) && !fresh.IsAir() &&
                fresh.HasStackID && fresh.StackID != 0) {
                item = fresh;
            }
        }
        // ★ 复用窗口：镜像不可信，以开窗时的快照为准 ★
        // 见复用处说明：窗口开着时 window 0 会被铁砧的容器内容覆盖成空气。
        // 快照里那一格是本波刚 give/附魔完、还没被覆盖的真实值；每成功改名一件，
        // 下面就用回执里的新 stack id 把它刷新一次，所以复用多少次都是新鲜的。
        if (anvilReused) {
            const bool snapOk = s_snapValid && s_snapWin == reuseWinId &&
                                s_snapX == pos.x && s_snapY == pos.y && s_snapZ == pos.z &&
                                static_cast<size_t>(hotbarSlot) < s_snapInv.size();
            if (snapOk) {
                const SlotItem& snapItem = s_snapInv[hotbarSlot];
                if (!snapItem.IsAir() && snapItem.HasStackID && snapItem.StackID != 0) {
                    if (item.IsAir() || !item.HasStackID || item.StackID == 0 ||
                        item.StackID != snapItem.StackID) {
                        LOG(LOG_VERBOSE, "[anvil] reuse: mirror slot=", (int)hotbarSlot,
                            " stack=", (item.HasStackID ? item.StackID : 0),
                            " air=", item.IsAir() ? 1 : 0,
                            " -> snapshot stack=", snapItem.StackID,
                            " count=", (int)snapItem.Count);
                    }
                    item = snapItem;
                } else if (expectedStackId == 0) {
                    // 快照这一格也是空的、插件又没给 id：必须留痕，否则只能看到
                    // 一句 not found 却不知道该怪谁。
                    LOG(LOG_WARN, "[anvil] reuse but snapshot slot=", (int)hotbarSlot,
                        " is air (snapWin=", (int)s_snapWin,
                        " win=", (int)reuseWinId, " slots=", (int)s_snapInv.size(), ")");
                }
            } else {
                LOG(LOG_WARN, "[anvil] reuse but no usable snapshot (valid=",
                    s_snapValid ? 1 : 0, " snapWin=", (int)s_snapWin,
                    " win=", (int)reuseWinId, " slots=", (int)s_snapInv.size(), ")");
            }
        }
    }
    // ★ 全新开窗：在这里抓可信快照 ★
    // 走到这里 `item` 已经是「开窗后背包重发」里的权威值（带 /enchant 的 NBT 与
    // 新 stack id）。此刻整份 window 0 刚被服务端重发过，抓下来的其它格（本波还没
    // 改名的那几件）也是真实内容，正好给后续复用窗口用。
    if (!anvilReused) {
        std::vector<SlotItem> freshInv;
        if (BlockDataStore::GetInventory(freshInv) && !freshInv.empty()) {
            s_snapInv   = freshInv;
            s_snapValid = true;
            if (static_cast<size_t>(hotbarSlot) < s_snapInv.size() &&
                !item.IsAir() && item.HasStackID) {
                s_snapInv[hotbarSlot] = item;   // 以刷新后的权威值为准
            }
            s_snapX = pos.x; s_snapY = pos.y; s_snapZ = pos.z;
            // 快照里快捷栏有几格非空 —— 复用能不能用，全看这个数
            int nonAir = 0;
            for (size_t i = 0; i < 9 && i < s_snapInv.size(); ++i) {
                if (!s_snapInv[i].IsAir()) ++nonAir;
            }
            LOG(LOG_VERBOSE, "[anvil] snapshot taken win=", (int)s_snapWin,
                " slots=", (int)s_snapInv.size(), " hotbarNonAir=", nonAir,
                " target=", (int)hotbarSlot,
                " stack=", (item.HasStackID ? item.StackID : 0));
        } else {
            s_snapValid = false;
            s_snapInv.clear();
            LOG(LOG_INFO, "[anvil] snapshot unavailable (no inventory mirror)");
        }
    }
    // ★ 插件已知的 (slot, stack id, count)：镜像不可信时直接用它 ★
    // 铁砧阶段前插件刚 /tp 过，window 0 镜像被整片重置成空气；铁砧的 ContainerOpen
    // 只补回被请求的那一格（实测 hotbarNonAir=1），所以一批多件时第 2 件起必然
    // 查不到 stack id，报 "item on specific inventory slot not found"。
    // 插件那边每件在 /enchant 之后都拿到了服务端认可的 stack id，传下来即可。
    if (expectedStackId != 0) {
        SlotItem known{};
        known.NetworkID  = 1;       // 占位：rename 请求只带 StackID/Count，不带网络 id
        known.Count      = expectedCount ? expectedCount : 1;
        known.StackID    = expectedStackId;
        known.HasStackID = true;
        if (item.IsAir() || !item.HasStackID || item.StackID != expectedStackId) {
            LOG(LOG_VERBOSE, "[anvil] use plugin stack id slot=", (int)hotbarSlot,
                " stack=", (int)expectedStackId, " count=", (int)known.Count,
                " (mirror stack=", (item.HasStackID ? item.StackID : 0),
                " air=", item.IsAir() ? 1 : 0, ")");
            item = known;
        }
    }
    // 到这里还拿不到，就是真的没有这一格（或被别的东西占掉了）。
    if (item.IsAir() || !item.HasStackID || item.StackID == 0) {
        return strdup_alloc("item on specific inventory slot not found");
    }

    // neomega 会 double check 容器 0 号槽存在（拿不到就无法继续）
    if (anvilSlots.empty()) return strdup_alloc("specific container slot not found");

    // ---- ② 一条 ItemStackRequest 原子完成「搬进铁砧 → 改名 → 消耗 → 取回」 ----
    // 与 flowers-for-machines 的 Renaming.Make 逐字段一致：
    //   take 背包原槽 → {anvil_input, 1}；optional(FilterStrings=[新名], cause=3)；
    //   consume {anvil_input, 1}，StackID = 本请求 RequestID；
    //   place {created_output, 0x32} → 背包原槽，StackID 同上。
    // ★ 必须一条请求 ★ 旧实现先 put 再 rename，期间服务端已推「背包原槽为空」，
    //   同批下一件读镜像就会看到空槽（实测鞘翅从背包消失，槽 2 变 -1）。
    // 空名字不进来：无自定义名的物品直接等 /enchant 后重签的 stack id。
    // 重签的 stack id，不需要为了「刷新 id」把物品搬进铁砧再搬回。
    if (name.empty()) return strdup_alloc("rename name is empty");

    const int32_t reqRename = next_item_request_id();
    const uint8_t count     = static_cast<uint8_t>(item.Count > 255 ? 255 : item.Count);

    ItemStackRequestEntry rRename;
    rRename.RequestID = reqRename;
    {
        StackRequestAction mv;
        mv.Type  = kSRTake;                    // 参考实现 move 用 TakeStackRequestAction
        mv.Count = count;
        mv.Source.ContainerID    = kContHotbarAndInventory;   // 背包（含快捷栏）
        mv.Source.Slot           = hotbarSlot;
        mv.Source.StackID        = item.StackID;
        mv.Destination.ContainerID = kContAnvilInput;
        mv.Destination.Slot        = 1;
        mv.Destination.StackID     = 0;        // 输入槽此时为空
        rRename.Actions.push_back(mv);

        StackRequestAction opt;
        opt.Type = kSROptional;
        opt.RecipeNetworkID   = 0;
        opt.FilterStringIndex = 0;
        rRename.Actions.push_back(opt);

        StackRequestAction consume;
        consume.Type = kSRConsume;
        consume.Count = count;
        consume.Source.ContainerID = kContAnvilInput;
        consume.Source.Slot        = 1;
        consume.Source.StackID     = reqRename;   // 同一请求内新建堆栈 = RequestID
        rRename.Actions.push_back(consume);

        StackRequestAction back;
        back.Type  = kSRPlace;
        back.Count = count;
        back.Source.ContainerID    = kContCreatedOutput;
        back.Source.Slot           = 0x32;        // 参考实现字面量 50
        back.Source.StackID        = reqRename;
        back.Destination.ContainerID = kContHotbarAndInventory;
        back.Destination.Slot        = hotbarSlot;
        back.Destination.StackID     = reqRename; // 参考实现：目标 StackID = RequestID
        rRename.Actions.push_back(back);

        rRename.CustomNames.push_back(name);      // filter_string_index 0 -> 新名字
        rRename.Cause = 3;                        // FilterCauseAnvilText
    }

    std::vector<ItemStackRequestEntry> reqs;
    reqs.push_back(rRename);

    std::vector<ItemStackResponseEntry> resps;
    std::string err;
    for (size_t ri = 0; ri < reqs.size(); ++ri) {
        for (size_t ai = 0; ai < reqs[ri].Actions.size(); ++ai) {
            const StackRequestAction& a = reqs[ri].Actions[ai];
            LOG(LOG_VERBOSE, "[anvil] send req=", (int)reqs[ri].RequestID, " act#", (int)ai,
                " type=", (unsigned)a.Type,
                " src=", (unsigned)a.Source.ContainerID, "/", (unsigned)a.Source.Slot,
                "/", a.Source.StackID,
                " dst=", (unsigned)a.Destination.ContainerID, "/", (unsigned)a.Destination.Slot,
                "/", a.Destination.StackID, " n=", (unsigned)a.Count);
        }
    }
    if (!run_item_stack_txn(c, reqs, resps, err, 3000)) return strdup_alloc(err);

    // ---- 诊断：把请求与回执逐条打出来 ----
    // 之前只知道「搬运 49」，看不出物品是在哪一步被服务端留在铁砧里的。
    LOG(LOG_VERBOSE, "[anvil] req slot=", (int)hotbarSlot, " name=\"", name, "\"",
        " stack=", item.StackID, " count=", (int)count,
        " reqs=", (int)reqs.size(), " resps=", (int)resps.size());
    for (size_t ri = 0; ri < resps.size(); ++ri) {
        const ItemStackResponseEntry& e = resps[ri];
        std::string cdesc;
        for (size_t ci2 = 0; ci2 < e.Containers.size(); ++ci2) {
            const ItemStackResponseContainer& ct = e.Containers[ci2];
            for (size_t si = 0; si < ct.Slots.size(); ++si) {
                const ItemStackResponseSlotInfo& sl = ct.Slots[si];
                cdesc += fmt(" [c=%u s=%u id=%d n=%u]", (unsigned)ct.SlotType,
                             (unsigned)sl.Slot, sl.ItemStackID, (unsigned)sl.Count);
            }
        }
        LOG(LOG_VERBOSE, "[anvil] resp id=", e.RequestID, " status=", (unsigned)e.Status,
            " containers=", (int)e.Containers.size(), " slots=", cdesc);
    }
    {
        SlotItem after{};
        bool has = inventory_slot_copy(hotbarSlot, after);
        LOG(LOG_VERBOSE, "[anvil] after-txn slot=", (int)hotbarSlot, " has=", has ? 1 : 0,
            " air=", (after.IsAir() ? 1 : 0), " stackid=", (after.HasStackID ? after.StackID : 0),
            " count=", (int)after.Count);
    }

    // 回执按 RequestID 定位而不是按位置下标：上游注明「命名成功时最后一条的 RequestID 可能变化」，
    // 且本服会把应答拆包，位置顺序不保证与请求顺序一致。
    auto findResp = [&resps](int32_t id) -> const ItemStackResponseEntry* {
        for (size_t i = 0; i < resps.size(); i++) {
            if (resps[i].RequestID == id) return &resps[i];
        }
        return nullptr;
    };
    const ItemStackResponseEntry* rpRename = findResp(reqRename);
    if (!rpRename) {
        force_clear_hotbar_slot(c, hotbarSlot);
        return strdup_alloc("client and server out of sync in maintained info (rename item with anvil)");
    }
    if (rpRename->Status != 0) {
        // 状态码带出来：49=FailedToValidateSrcSlot、50=FailedToValidateDstSlot、
        // 55=CannotPlaceItem、61=InvalidSourceContainer（网易枚举，见 _comment_backup）。
        return strdup_alloc(fmt("server rejected item stack request (rename=%u)",
                                (unsigned)rpRename->Status));
    }

    // ---- ③ 上游最后一步：把改名后的物品丢出去 ----
    // 这一格的 stack id 必须从**回执**里取，不能回读背包镜像：原子请求跑完后
    int32_t renamedStackId = 0;
    uint8_t renamedCount   = 0;
    for (size_t ri = 0; ri < resps.size(); ri++) {
        const ItemStackResponseEntry& e = resps[ri];
        for (size_t ci3 = 0; ci3 < e.Containers.size(); ci3++) {
            const ItemStackResponseContainer& cont = e.Containers[ci3];
            if (cont.SlotType != kContHotbarAndInventory && cont.SlotType != kContHotbar) continue;
            for (size_t si = 0; si < cont.Slots.size(); si++) {
                const ItemStackResponseSlotInfo& s = cont.Slots[si];
                if (s.Slot != hotbarSlot) continue;
                if (s.ItemStackID == 0) continue;
                renamedStackId = s.ItemStackID;
                renamedCount   = s.Count;
            }
        }
    }
    if (renamedStackId == 0) {
        if (dropItem) {
            // 丢弃模式：回执里查不到这一格，交给镜像判据报它自己的错，不要瞎猜一个
            // stack id 发出去。
            if (!drop_item_from_hotbar_impl(c, hotbarSlot, err)) return strdup_alloc(err);
            return nullptr;
        }
        // 保留模式（drop_item=0）：**绝不能丢物品**。能走到这里说明服务端这次的应答
        // 没带该槽的 slot 信息，但原子 rename 状态是成功，物品确实就在 hotbarSlot 上。
        // **必须手工恢复背包镜像**，否则插件读该格得到空、报「锻造后槽内没有物品」。
        // 本服的 stack id 是 request id 语义（见上面 consume/place 都用 reqRename），
        // 所以用 reqRename 作为该格的新 stack id。
        {
            SlotItem restored = item;
            restored.StackID    = reqRename;
            restored.HasStackID = true;
            restored.Count      = (item.Count > 0) ? item.Count : (uint16_t)1;
            if (BlockDataStore::SetSlot(0, hotbarSlot, restored)) {
                EngineResyncHeldItem();
            }
            LOG(LOG_INFO, "[anvil] renamed slot=", (int)hotbarSlot,
                " no stack id in response; restored stack=", reqRename,
                " count=", (int)restored.Count, " (drop_item=0)");
            snapSet(hotbarSlot, restored);      // 快照跟上新的 stack id
            // 把服务端认可的 stack id 直接带回 Python：插件开箱后读镜像拿到的是
            // 可能被 ContainerClose 覆盖的旧值，靠它搬运必报 status=49。
            // 返回值格式 "ok:<stack>:<count>"。
            return strdup_alloc(fmt("ok:%d:%d", (int)reqRename, (int)restored.Count));
        }
    }
    if (!dropItem) {
        // 保留模式：物品就留在 hotbarSlot 里（服务端已按 rename 请求放回）。
        // ⚠ 仍然**手工恢复背包镜像**：服务端推送可能还停在这一格被搬空的中间态。
        {
            SlotItem restored = item;
            restored.StackID    = renamedStackId;
            restored.HasStackID = true;
            restored.Count      = (renamedCount > 0) ? (uint16_t)renamedCount : item.Count;
            if (BlockDataStore::SetSlot(0, hotbarSlot, restored)) {
                EngineResyncHeldItem();
            }
            LOG(LOG_INFO, "[anvil] renamed slot=", (int)hotbarSlot, " stack=", renamedStackId,
                " count=", (int)renamedCount, " net=", (int)restored.NetworkID,
                " kept in place (drop_item=0)");
            snapSet(hotbarSlot, restored);      // 快照跟上新的 stack id
            return strdup_alloc(fmt("ok:%d:%d", (int)renamedStackId,
                                    (int)(renamedCount > 0 ? renamedCount : item.Count)));
        }
    }
    if (!drop_item_from_hotbar_impl(c, hotbarSlot, err, renamedStackId, renamedCount)) {
        return strdup_alloc(err);
    }
    snapSet(hotbarSlot, SlotItem{});            // 丢出去了：快照里这一格清空
    return nullptr;
}

} // extern "C" 暂停：以下 helper 返回 std::string，留在块内会触发 C4190

// ---- 方块名 <-> hash ----
// BlockRegistry.h 的表按 hash 升序排列（SubChunkClient::Lookup 用二分查找），
// hash -> name 是 O(log n)；name -> hash 需线性扫描（约 15845 条，仅插件偶尔调用）。

// 实现已收敛：原来本文件与 Packets/SubChunkClient.cpp 各有一份
static bool block_hash_to_name(uint32_t hash, std::string& name, std::string& states) {
    return SubChunkClient::Lookup(hash, name, states);
}
// 按名字找默认状态的 hash（返回首个匹配项）；找不到返回 false，找到写入 out。
// ⚠ 用 bool + uint32 输出，而不是「返回 int32、-1 表示失败」：方块 hash 是 32 位无符号，
// （完整说明见 _comment_backup 同名文件）
typedef std::unordered_map<std::string, std::vector<uint32_t>> BlockNameIndex;

static const BlockNameIndex& block_name_index() {
    static const BlockNameIndex idx = [] {
        BlockNameIndex m;
        m.reserve(kBlockRegistryCount * 2);
        for (size_t i = 0; i < kBlockRegistryCount; i++) {
            m[kBlockRegistry[i].name].push_back((uint32_t)i);
        }
        return m;
    }();
    return idx;
}

// 取 '[' 之前的部分（允许 "minecraft:stone[state]" 这种写法）。
static std::string block_name_base(const std::string& want) {
    const size_t br = want.find('[');
    return (br == std::string::npos) ? want : want.substr(0, br);
}

static bool block_name_to_hash_u32(const std::string& want, uint32_t& out) {
    if (want.empty()) return false;
    const std::string base = block_name_base(want);
    const BlockNameIndex& idx = block_name_index();
    auto it = idx.find(base);
    if (it == idx.end() || it->second.empty()) return false;
    out = kBlockRegistry[it->second[0]].hash;   // 无 states 时取第一条（与原行为一致）
    return true;
}

extern "C" { // 恢复 C 链接段（方块名 <-> hash 的 API 实现）

GoInt32 GetBlockRuntimeID(char* blockID) {
    uint32_t h = 0;
    if (!blockID || !block_name_to_hash_u32(blockID, h)) return -1;
    return (GoInt32)h;
}

int32_t GetBlockRuntimeIDByName(const char* block_name) {
    uint32_t h = 0;
    if (!block_name || !block_name_to_hash_u32(block_name, h)) return -1;
    return (int32_t)h;
}

// (name, states) -> hash。states 按**结构化 JSON** 比较（忽略空白与键序）：
// ⚠ states_json == nullptr 才表示「没有提供 states」，此时退化为按名字取第一条；
bool TryGetBlockRuntimeIDByNameAndStates(const char* block_name, const char* states_json, uint32_t& out) {
    if (!block_name) return false;
    if (!states_json) return block_name_to_hash_u32(block_name, out);
    const std::string wantName = block_name;
    const std::string wantStates = states_json;

    Json::Value want;
    if (wantStates.empty() || wantStates == "{}") {
        want = Json::Value(Json::objectValue);
    } else {
        Json::Reader reader;
        if (!reader.parse(wantStates, want)) return false;
    }
    // 只扫同名的那几条（通常 1～几十条），而不是全表 15845 条。
    const BlockNameIndex& idx = block_name_index();
    auto it = idx.find(wantName);
    if (it == idx.end()) return false;
    for (uint32_t i : it->second) {
        const std::string& haveStates = kBlockRegistry[i].states;
        Json::Value have;
        if (haveStates.empty() || haveStates == "{}") {
            have = Json::Value(Json::objectValue);
        } else {
            Json::Reader reader;
            if (!reader.parse(haveStates, have)) continue;
        }
        if (have == want) { out = kBlockRegistry[i].hash; return true; }
    }
    return false;
}

// 兼容旧签名（-1 = 未找到）。⚠ 最高位为 1 的合法 hash 经此返回是负数，
// 调用方若用 <0 判失败会误判 —— 需要区分「找到/未找到」时用上面的 Try 版本。
int32_t GetBlockRuntimeIDByNameAndStates(const char* block_name, const char* states_json) {
    uint32_t h = 0;
    if (!TryGetBlockRuntimeIDByNameAndStates(block_name, states_json, h)) return -1;
    return (int32_t)h;
}

// 语义：把 hash 还原成方块名（prism.get_block_name 的第二段）。
char* GetBlockPosition(int32_t runtime_id) {
    std::string name, states;
    if (!block_hash_to_name((uint32_t)runtime_id, name, states)) return nullptr;
    return strdup_alloc(name);
}

// 注意：未命中路径会阻塞至多 timeout 毫秒（内部共 3 次尝试），
// 插件调用方应避免在高频循环中对**未缓存区域**使用；已缓存区域无网络往返。
// 返回 true 表示已确定方块，hash 写入 out（32 位无符号，不受最高位影响）。
bool TryGetBlockRuntimeIDByBlockPos(int64_t x, int64_t y, int64_t z, uint32_t& out) {
    // ① 缓存命中：直接返回服务端 palette 里的**原始 hash**。
    // ⚠ 优先用服务端原始 hash，不猜：本地注册表可能缺少该版本的状态变体，
    uint32_t cached_hash = 0;
    std::string cached_name, cached_states;
    if (SubChunkClient::TryGetCachedBlockHash((int)x, (int)y, (int)z,
                                              cached_hash, cached_name, cached_states)) {
        if (cached_hash) { out = cached_hash; return true; }
        // 网易 1.21.90 的方块实体记录只给 name/states、没有 palette hash，
        // 此时用注册表按 (name, states) 反查；仍查不到才判定该坐标不可用。
        if (!cached_name.empty()) {
            return TryGetBlockRuntimeIDByNameAndStates(cached_name.c_str(), cached_states.c_str(), out);
        }
        return false;
    }

    // ② 未命中：同步拉取。RequestBlocks 解析时会顺带把该子区块写入缓存，
    //    因此这里不需要再补一次 CacheSubChunk。
    const int32_t ox = (int32_t)floor_div(x, 16);
    const int32_t oy = (int32_t)floor_div(y, 16);
    const int32_t oz = (int32_t)floor_div(z, 16);

    std::vector<std::array<int8_t, 3>> offsets = { { 0, 0, 0 } };
    std::vector<SubChunkClient::BlockData> blocks;
    if (!SubChunkClient::RequestBlocks(ox, oy, oz, offsets, blocks, 500)) return false;

    for (const auto& b : blocks) {
        if (b.x == (int)x && b.y == (int)y && b.z == (int)z) {
            if (b.hash) { out = b.hash; return true; }
            if (!b.name.empty()) {
                return TryGetBlockRuntimeIDByNameAndStates(b.name.c_str(), b.states_json.c_str(), out);
            }
            return false;
        }
    }
    return false;
}

// 兼容旧签名（-1 = 未找到）。⚠ 最高位为 1 的合法 hash 经此返回是负数。
int32_t GetBlockRuntimeIDByBlockPos(int64_t x, int64_t y, int64_t z) {
    uint32_t h = 0;
    if (!TryGetBlockRuntimeIDByBlockPos(x, y, z, h)) return -1;
    return (int32_t)h;
}

// 旧版数值 ID -> hash。
// ⚠ 这不是「尚未实现」，而是**协议里已经不存在这份数据**：1.21 起方块标识全面改为
int32_t GetBlockRuntimeIDByLegacy(int32_t legacy_id) {
    (void)legacy_id;
    static std::mutex logMutex;
    static bool logged = false;
    {
        std::lock_guard<std::mutex> lk(logMutex);
        if (!logged) {
            logged = true;
            LOG(LOG_WARN, "[NeoLib] GetBlockRuntimeIDByLegacy: 1.21 起协议已移除 legacy 数值 ID，"
                          "本函数固定返回 -1，请改用 GetBlockRuntimeID(name)");
        }
    }
    return -1;
}

// 放置命令方块（neomega c_api PlaceCommandBlock -> HighLevelPlaceCommandBlock）。
// ⚠ 仍未包含的部分（**不假装做了**）：上游还有一段前置 ——

void PlaceCommandBlock(char* option) {
    if (!option || !*option) return;

    std::shared_ptr<ConnectInstance> conn = g_connection_snapshot();
    if (!conn) {
        LOG(LOG_WARN, "[NeoLib] PlaceCommandBlock: 连接已断开，命令被丢弃");
        return;
    }

    Json::Value root;
    Json::CharReaderBuilder builder;
    JSONCPP_STRING errs;
    std::istringstream stream(option);
    if (!Json::parseFromStream(builder, stream, &root, &errs)) {
        LOG(LOG_WARN, "[NeoLib] PlaceCommandBlock: option 不是合法 JSON: ", errs);
        return;
    }

    // 以下字段全部来自插件提供的 option JSON：get 只保证键存在默认值，asInt/asString/
    int x = 0, y = 0, z = 0;
    std::string blockName;
    std::string blockState;
    std::string cmd;      // 在 try 内赋值；下方重试循环还要用，声明必须在外层
    CommandBlockUpdate upd;
    try {
        x = root.get("X", 0).asInt();
        y = root.get("Y", 0).asInt();
        z = root.get("Z", 0).asInt();

        blockName  = root.get("BlockName", "command_block").asString();
        blockState = root.get("BlockState", "").asString();

        // 去掉 "minecraft:" 前缀（上游 strings.Replace(..., "minecraft:", "", 1)）
        static const std::string kMinecraftPrefix = "minecraft:";
        if (blockName.compare(0, kMinecraftPrefix.size(), kMinecraftPrefix) == 0) {
            blockName.erase(0, kMinecraftPrefix.size());
        }

        // 模式由方块名决定；未知名回落脉冲模式（上游 GenCommandBlockUpdateFromOption）
        uint32_t mode = CommandBlockModeImpulse;
        if (blockName == "repeating_command_block")      mode = CommandBlockModeRepeating;
        else if (blockName == "chain_command_block")     mode = CommandBlockModeChain;
        else if (blockName != "command_block")           blockName = "command_block";

        // setblock 命令（用 std::string 拼接而非 fmt()：fmt 的 512 字节缓冲对长 blockstate 会截断）
        cmd = "setblock " + std::to_string(x) + " " + std::to_string(y) + " " +
              std::to_string(z) + " " + blockName;
        if (!blockState.empty()) { cmd += " "; cmd += blockState; }
        // setblock 的发送放在下方重试循环里 —— 上游每次重试都重发 setblock + 78。

        upd.Block              = true;
        upd.Position           = BlockPos{ (int32_t)x, (int32_t)y, (int32_t)z };
        upd.Mode               = mode;
        upd.NeedsRedstone      = root.get("NeedRedStone", false).asBool();
        upd.Conditional        = root.get("Conditional", false).asBool();
        upd.Command            = root.get("Command", "").asString();
        upd.LastOutput         = "";
        upd.Name               = root.get("Name", "").asString();
        upd.FilteredName       = upd.Name;
        upd.ShouldTrackOutput  = root.get("ShouldTrackOutput", false).asBool();
        {
            const int delay = root.get("TickDelay", 0).asInt();
            upd.TickDelay = static_cast<uint32_t>(delay < 0 ? 0 : delay);
        }
        upd.ExecuteOnFirstTick = root.get("ExecuteOnFirstTick", false).asBool();
    }
    catch (const Json::Exception& e) {
        LOG(LOG_WARN, "[NeoLib] PlaceCommandBlock: option 字段类型非法，已拒绝: ", e.what());
        return;
    }

    // ---- 回读校验 + 重试（M47，照抄 neomega highLevelPlaceCommandBlock 的判定）----
    // 上游的判定链：id 必须等于 "CommandBlock"；Command（两侧 trim 后）必须相等，
    const std::string wantCommand = trim_ascii_space(upd.Command);
    const std::string wantName    = upd.Name;

    const int kMaxRetry = 3;
    const int kReadbackTimeoutMs = 3000;
    std::string lastErr = "not attempted";

    // 等待基准：命令块已在本地缓存里变成 CommandBlock。
    for (int attempt = 0; attempt < kMaxRetry; ++attempt) {
        send_command_need_response(cmd.c_str(), "", CommandOriginType::Player);
        conn->WritePacket(upd);
        SubChunkClient::WaitCachedBlock((int)x, (int)y, (int)z, 0, 400, true);   // 方块已落地（非空气）

        DecodedStructure decoded;
        std::string err;
        const bool got = StructureRequestManager::Request(
            conn.get(), StructureRequestManager::MakeUniqueName(),
            BlockPos{(int32_t)x, (int32_t)y, (int32_t)z}, BlockPos{1, 1, 1},
            NeoGetLocalPlayerUniqueId(), decoded, err, kReadbackTimeoutMs);

        if (!got) {
            lastErr = err;
            if (err.find("timeout") != std::string::npos) {
                LOG(LOG_WARN, "[NeoLib] PlaceCommandBlock: 回读超时（",
                    err, "）—— 目标服务端可能不响应 StructureTemplateDataRequest(132)，"
                    "不再重试；包已发出但无法校验");
                break;
            }
            continue;
        }
        if (decoded.blockEntities.empty()) {
            lastErr = "readback carried no block_entity_data";
            continue;
        }

        bool matched = false;
        for (const auto& kv : decoded.blockEntities) {
            const DecodedStructure::BlockEntity& be = kv.second;
            bool ok = true;
            if (be.GetString("id") != "CommandBlock") {
                ok = false;
                lastErr = "readback id != CommandBlock";
            } else {
                const std::string gotCommand = trim_ascii_space(be.GetString("Command"));
                if (gotCommand != wantCommand) {
                    ok = false;
                    lastErr = "readback Command mismatch";
                    if (gotCommand == "***") {
                        LOG(LOG_ERROR, "[NeoLib] PlaceCommandBlock: 网易把命令掩码成 ***，"
                                       "已放弃（重试无意义）");
                        return;
                    }
                } else if (be.GetString("CustomName") != wantName) {
                    ok = false;
                    lastErr = "readback CustomName mismatch";
                }
            }
            if (ok) { matched = true; break; }
        }

        if (matched) {
            LOG(LOG_INFO, "[NeoLib] PlaceCommandBlock: 回读校验通过（第 ", attempt + 1, " 次尝试）");
            return;
        }
    }

    LOG(LOG_WARN, "[NeoLib] PlaceCommandBlock: 回读校验未通过，已重试 ", kMaxRetry,
        " 次（最后原因：", lastErr, "）");
}

// M47：结构请求（132/133）—— 协议里读方块 / 方块实体 NBT 的唯一路径
// 返回契约（与同文件其它 char* API 不同，这里写明确）：

static char* json_error_result(const std::string& msg)
{
    Json::Value root(Json::objectValue);
    root["success"] = false;
    root["error"]   = msg;
    return strdup_alloc(json_to_compact_string(root));
}

char* RequestStructure(int64_t x, int64_t y, int64_t z,
                       int32_t size_x, int32_t size_y, int32_t size_z,
                       const char* structure_name, int32_t timeout_ms)
{
    std::shared_ptr<ConnectInstance> conn = g_connection_snapshot();
    if (!conn) return json_error_result("not connected");

    const std::string name = (structure_name && *structure_name)
                                 ? std::string(structure_name)
                                 : StructureRequestManager::MakeUniqueName();

    DecodedStructure decoded;
    std::string err;
    if (!StructureRequestManager::Request(
            conn.get(), name,
            BlockPos{static_cast<int32_t>(x), static_cast<int32_t>(y), static_cast<int32_t>(z)},
            BlockPos{size_x, size_y, size_z},
            NeoGetLocalPlayerUniqueId(), decoded, err, timeout_ms)) {
        return json_error_result(err);
    }

    Json::Value root(Json::objectValue);
    root["success"]        = true;
    root["structure_name"] = name;
    root["format_version"] = decoded.formatVersion;

    Json::Value origin(Json::arrayValue);
    origin.append(decoded.originX);
    origin.append(decoded.originY);
    origin.append(decoded.originZ);
    root["origin"] = origin;

    Json::Value size(Json::arrayValue);
    size.append(decoded.sizeX);
    size.append(decoded.sizeY);
    size.append(decoded.sizeZ);
    root["size"] = size;

    Json::Value palette(Json::arrayValue);
    for (const auto& pe : decoded.palette) {
        Json::Value e(Json::objectValue);
        e["name"] = pe.name;
        Json::Value st(Json::objectValue);
        for (const auto& kv : pe.states) st[kv.first] = kv.second;
        e["states"] = st;
        // val / version 必须原样带出去：Python 侧写 mcstructure 时要原值回填。
        // version 写错会让客户端按旧版本跑方块升级表，新状态名不被识别，
        // 整个调色板条目判非法 —— 表现就是「导入之后那个方块没了」。
        e["val"]     = pe.val;
        e["version"] = pe.version;
        palette.append(e);
    }
    root["palette"] = palette;

    Json::Value fg(Json::arrayValue);
    for (int32_t v : decoded.foreground) fg.append(static_cast<Json::Int>(v));
    root["foreground"] = fg;

    Json::Value bg(Json::arrayValue);
    for (int32_t v : decoded.background) bg.append(static_cast<Json::Int>(v));
    root["background"] = bg;

    Json::Value blocks(Json::arrayValue);
    for (const auto& kv : decoded.blockEntities) {
        const DecodedStructure::BlockEntity& be = kv.second;
        Json::Value b(Json::objectValue);
        b["x"]    = be.x;
        b["y"]    = be.y;
        b["z"]    = be.z;
        b["name"] = decoded.BlockNameAt(be.x, be.y, be.z);
        b["nbt"]  = nbt_tag_to_json(be.nbt, 0);
        blocks.append(b);
    }
    root["blocks"] = blocks;

    return strdup_alloc(json_to_compact_string(root));
}

char* GetBlockEntityNBT(int64_t x, int64_t y, int64_t z, int32_t timeout_ms)
{
    std::shared_ptr<ConnectInstance> conn = g_connection_snapshot();
    if (!conn) return json_error_result("not connected");

    const int32_t bx = static_cast<int32_t>(x);
    const int32_t by = static_cast<int32_t>(y);
    const int32_t bz = static_cast<int32_t>(z);

    DecodedStructure decoded;
    std::string err;
    if (!StructureRequestManager::Request(
            conn.get(), StructureRequestManager::MakeUniqueName(),
            BlockPos{bx, by, bz}, BlockPos{1, 1, 1},
            NeoGetLocalPlayerUniqueId(), decoded, err, timeout_ms)) {
        return json_error_result(err);
    }

    const DecodedStructure::BlockEntity* be = decoded.FindBlockEntity(bx, by, bz);

    Json::Value root(Json::objectValue);
    root["success"] = true;
    root["name"]    = decoded.BlockNameAt(bx, by, bz);
    // found=false 表示该位置本来就没有方块实体数据（例如放的是普通石头），
    // 这不是错误，故 success 仍为 true。
    root["found"] = (be != nullptr);
    root["nbt"]   = be ? nbt_tag_to_json(be->nbt, 0) : Json::Value(Json::objectValue);

    return strdup_alloc(json_to_compact_string(root));
}

int64_t NeoStructureRequestPendingCount(void)
{
    return static_cast<int64_t>(StructureRequestManager::PendingCount());
}

// M48：方块 NBT 写入器（FFM `nbt_assigner` 的对等物）
// ⚠ 与 FFM 的实现差异（**有意为之**，在此一次说清）：

// 解析「方块实体 NBT 的 JSON」：优先按方块名的 schema 定型，失败则报错。
// block_name 为空时走通用推断（此时 number 一律 Int/Double，`__t` 标注仍可用）。
static bool parse_block_nbt_json(const std::string& blockName, const std::string& json,
                                 nbt::Tag& out, std::string& err)
{
    if (blockName.empty()) {
        // 无方块名 ⇒ 无 schema：借用「不存在的方块」会直接失败，故这里走一次显式包装：
        return blocknbt::BuildFromJsonRaw(json, out, err);
    }
    return blocknbt::BuildFromJson(blockName, json, out, err);
}

// 通用路径：写方块实体 NBT（BlockActorData(56)）
char* NeoWriteBlockActorNbt(int64_t x, int64_t y, int64_t z,
                            const char* block_name, const char* nbt_json)
{
    if (!nbt_json || !*nbt_json) return json_error_result("nbt_json is required");

    std::shared_ptr<ConnectInstance> conn = g_connection_snapshot();
    if (!conn) return json_error_result("not connected");

    nbt::Tag tag;
    std::string err;
    if (!parse_block_nbt_json(block_name ? std::string(block_name) : std::string(),
                              nbt_json, tag, err)) {
        return json_error_result(err);
    }
    if (tag.type() != nbt::Type::Compound) {
        return json_error_result("block entity NBT must be a compound");
    }

    BlockActorData pkt;
    pkt.Position = BlockPos{static_cast<int32_t>(x), static_cast<int32_t>(y),
                            static_cast<int32_t>(z)};
    pkt.SetNBT(std::move(tag));

    std::vector<unsigned char> buf;
    std::string serr;
    if (!pkt.TrySerialize(buf, serr)) {
        // NBT 编码失败（超深 / 超长）时**不能**退化成「发了空 NBT 包」当成成功
        return json_error_result("block actor NBT encode failed: " + serr);
    }
    if (conn->WritePacket(pkt) < 0) {
        return json_error_result("write BlockActorData failed (connection closed)");
    }

    Json::Value root(Json::objectValue);
    root["success"]  = true;
    root["position"] = Json::Value(Json::arrayValue);
    root["position"].append(static_cast<Json::Int64>(x));
    root["position"].append(static_cast<Json::Int64>(y));
    root["position"].append(static_cast<Json::Int64>(z));
    root["bytes"]    = static_cast<Json::Int>(buf.size());
    return strdup_alloc(json_to_compact_string(root));
}

// 告示牌语义层：一次调用写完整块牌（正反各四行 + 颜色 + 发光 + 上蜡）
// （完整说明见 _comment_backup 同名文件）
char* NeoWriteSignText(int64_t x, int64_t y, int64_t z,
                       const char* front, const char* back,
                       int32_t color_argb, int32_t glowing, int32_t waxed,
                       int32_t legacy, int32_t hanging)
{
    std::shared_ptr<ConnectInstance> conn = g_connection_snapshot();
    if (!conn) return json_error_result("not connected");

    std::vector<std::string> fl, bl;
    std::string err;
    parse_sign_lines(front, fl, err);
    parse_sign_lines(back,  bl, err);

    const bool glow = (glowing != 0);
    const bool leg  = (legacy  != 0);
    const int32_t argb = (color_argb == -1) ? static_cast<int32_t>(0xFF000000u) : color_argb;

    Json::Value root(Json::objectValue);
    root["id"]        = hanging ? "HangingSign" : "Sign";
    {   // isMovable 必须是 TAG_Byte，靠推断会变成 TAG_Int
        Json::Value mv(Json::objectValue);
        mv["__t"] = "byte";
        mv["v"]   = 1;
        root["isMovable"] = mv;
    }
    // 基岩版真名是 IsWaxed（kSign 字段表也是这个）；isWaxed 保留给老解析器。
    root["IsWaxed"]   = (waxed != 0) ? 1 : 0;
    root["isWaxed"]   = (waxed != 0) ? 1 : 0;
    root["x"]         = static_cast<Json::Int>(x);
    root["y"]         = static_cast<Json::Int>(y);
    root["z"]         = static_cast<Json::Int>(z);
    root["FrontText"] = sign_text_compound(fl, color_argb, glow);
    root["BackText"]  = sign_text_compound(bl, color_argb, glow);
    // 服务端下发的 Sign 自带 LockedForEditingBy=-1（没人锁编辑）。缺这个字段
    // 部分服务端会按「正在被编辑」处理，直接忽略整条 56 包。
    root["LockedForEditingBy"] = static_cast<Json::Int>(-1);

    if (leg) {
        // 老服务端读根上的平铺字段；新版读 FrontText，两套同时给不会冲突。
        std::string joined;
        for (size_t i = 0; i < 4; ++i) {
            if (i) joined.push_back('\n');
            if (i < fl.size()) joined += fl[i];
        }
        root["Text"]          = joined;
        root["SignTextColor"] = static_cast<Json::Int>(argb);
        root["GlowingText"]   = glow ? 1 : 0;
    }

    nbt::Tag tag;
    // 这里借 oak_sign 的 schema 拿 Sign 的字段表（kSign 只有 IsWaxed，
    // 必须用 kBlocks 里真有的方块名：早先这里写 "minecraft:oak_sign"，而表里
    const char* signBlock = hanging ? "minecraft:oak_hanging_sign"
                                    : "minecraft:standing_sign";
    if (!blocknbt::BuildFromJson(signBlock, json_to_compact_string(root), tag, err)) {
        return json_error_result("sign NBT build failed: " + err);
    }

    BlockActorData pkt;
    pkt.Position = BlockPos{static_cast<int32_t>(x), static_cast<int32_t>(y),
                            static_cast<int32_t>(z)};
    pkt.SetNBT(std::move(tag));

    std::vector<unsigned char> buf;
    std::string serr;
    if (!pkt.TrySerialize(buf, serr)) {
        return json_error_result("sign NBT encode failed: " + serr);
    }
    if (conn->WritePacket(pkt) < 0) {
        return json_error_result("write BlockActorData failed (connection closed)");
    }

    Json::Value out(Json::objectValue);
    out["success"]   = true;
    out["entity_id"] = hanging ? "HangingSign" : "Sign";
    out["position"]  = Json::Value(Json::arrayValue);
    out["position"].append(static_cast<Json::Int64>(x));
    out["position"].append(static_cast<Json::Int64>(y));
    out["position"].append(static_cast<Json::Int64>(z));
    out["bytes"]     = static_cast<Json::Int>(buf.size());
    out["lines"]     = static_cast<Json::Int>(fl.size() > 4 ? 4 : static_cast<int>(fl.size()));
    return strdup_alloc(json_to_compact_string(out));
}

// 批量写方块实体 NBT：一次往返写完整片告示牌 / 箱子
char* NeoWriteBlockActorNbtBatch(const char* batch_json, int32_t stop_on_error, int32_t delay_ms)
{
    if (!batch_json || !*batch_json) return json_error_result("batch_json is required");

    std::shared_ptr<ConnectInstance> conn = g_connection_snapshot();
    if (!conn) return json_error_result("not connected");

    Json::Value arr;
    {
        Json::CharReaderBuilder b;
        b["collectComments"] = false;
        std::string errs;
        const std::string s(batch_json);
        std::unique_ptr<Json::CharReader> r(b.newCharReader());
        if (!r->parse(s.data(), s.data() + s.size(), &arr, &errs)) {
            return json_error_result("invalid JSON: " + errs);
        }
    }
    if (!arr.isArray()) return json_error_result("batch_json must be a JSON array");
    if (arr.size() > 8192) return json_error_result("batch too large (max 8192 entries)");

    int sent = 0, failed = 0;
    Json::Value results(Json::arrayValue);

    for (Json::ArrayIndex i = 0; i < arr.size(); ++i) {
        const Json::Value& ent = arr[i];
        Json::Value item(Json::objectValue);
        item["index"] = static_cast<Json::Int>(i);

        if (!ent.isObject()) {
            item["ok"] = false; item["error"] = "entry must be an object";
            results.append(item); ++failed;
            if (stop_on_error) break;
            continue;
        }

        const int64_t x = nbt_json_int(ent, "x", 0);
        const int64_t y = nbt_json_int(ent, "y", 0);
        const int64_t z = nbt_json_int(ent, "z", 0);
        const std::string blockName = nbt_json_str(ent, "block", std::string());
        const Json::Value& nbtVal = ent["nbt"];

        if (!nbtVal.isObject()) {
            item["ok"] = false; item["error"] = "nbt must be a JSON object";
            results.append(item); ++failed;
            if (stop_on_error) break;
            continue;
        }

        nbt::Tag tag;
        std::string err;
        if (!parse_block_nbt_json(blockName, json_to_compact_string(nbtVal), tag, err)) {
            item["ok"] = false; item["error"] = err;
            results.append(item); ++failed;
            if (stop_on_error) break;
            continue;
        }
        if (tag.type() != nbt::Type::Compound) {
            item["ok"] = false; item["error"] = "block entity NBT must be a compound";
            results.append(item); ++failed;
            if (stop_on_error) break;
            continue;
        }

        BlockActorData pkt;
        pkt.Position = BlockPos{static_cast<int32_t>(x), static_cast<int32_t>(y),
                                static_cast<int32_t>(z)};
        pkt.SetNBT(std::move(tag));

        std::vector<unsigned char> buf;
        std::string serr;
        if (!pkt.TrySerialize(buf, serr)) {
            item["ok"] = false; item["error"] = "encode failed: " + serr;
            results.append(item); ++failed;
            if (stop_on_error) break;
            continue;
        }
        if (conn->WritePacket(pkt) < 0) {
            item["ok"] = false; item["error"] = "write BlockActorData failed (connection closed)";
            results.append(item); ++failed;
            break;   // 连接断了，后面的都没意义
        }

        item["ok"]    = true;
        item["bytes"] = static_cast<Json::Int>(buf.size());
        results.append(item); ++sent;

        if (delay_ms > 0 && i + 1 < arr.size()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
        }
    }

    Json::Value out(Json::objectValue);
    out["success"] = (failed == 0);
    out["sent"]    = sent;
    out["failed"]  = failed;
    out["total"]   = static_cast<Json::Int>(arr.size());
    out["results"] = results;
    return strdup_alloc(json_to_compact_string(out));
}

// 结构方块：StructureBlockUpdate(90)（字段是**平铺**的，不是 NBT，故从 JSON 逐个取）
char* NeoUpdateStructureBlock(int64_t x, int64_t y, int64_t z, const char* nbt_json)
{
    if (!nbt_json || !*nbt_json) return json_error_result("nbt_json is required");

    std::shared_ptr<ConnectInstance> conn = g_connection_snapshot();
    if (!conn) return json_error_result("not connected");

    Json::Value o;
    {
        Json::CharReaderBuilder b;
        b["collectComments"] = false;
        std::string errs;
        Json::String s = nbt_json;
        std::unique_ptr<Json::CharReader> r(b.newCharReader());
        if (!r->parse(s.data(), s.data() + s.size(), &o, &errs) || !o.isObject()) {
            return json_error_result("invalid NBT JSON: " + errs);
        }
    }

    StructureBlockUpdate pkt;
    pkt.Position            = BlockPos{static_cast<int32_t>(x), static_cast<int32_t>(y),
                                       static_cast<int32_t>(z)};
    pkt.StructureName       = nbt_json_str(o, "structureName", "");
    pkt.FilteredStructureName = pkt.StructureName;
    pkt.DataField           = nbt_json_str(o, "dataField", "");
    pkt.IncludePlayers      = nbt_json_bool(o, "includePlayers", false);
    pkt.ShowBoundingBox     = nbt_json_bool(o, "showBoundingBox", false);
    pkt.StructureBlockType  = static_cast<int32_t>(nbt_json_int(o, "data", StructureBlockUpdate::kTypeData));
    pkt.RedstoneSaveMode    = static_cast<int32_t>(nbt_json_int(o, "redstoneSaveMode",
                                                                StructureBlockUpdate::kRedstoneSaveMemory));
    pkt.ShouldTrigger       = nbt_json_bool(o, "isPowered", false);

    StructureSettings& st = pkt.Settings;
    st.PaletteName               = "default";
    st.IgnoreEntities            = nbt_json_bool(o, "ignoreEntities", false);
    st.IgnoreBlocks              = nbt_json_bool(o, "removeBlocks", false);
    st.AllowNonTickingChunks     = true;   // FFM structure_block.go:54 同值
    st.Size   = BlockPos{static_cast<int32_t>(nbt_json_int(o, "xStructureSize", 5)),
                         static_cast<int32_t>(nbt_json_int(o, "yStructureSize", 5)),
                         static_cast<int32_t>(nbt_json_int(o, "zStructureSize", 5))};
    st.Offset = BlockPos{static_cast<int32_t>(nbt_json_int(o, "xStructureOffset", 0)),
                         static_cast<int32_t>(nbt_json_int(o, "yStructureOffset", -1)),
                         static_cast<int32_t>(nbt_json_int(o, "zStructureOffset", 0))};
    st.LastEditingPlayerUniqueID = NeoGetLocalPlayerUniqueId();
    st.Rotation        = static_cast<uint8_t>(nbt_json_int(o, "rotation", 0));
    st.Mirror          = static_cast<uint8_t>(nbt_json_int(o, "mirror", 0));
    st.AnimationMode   = static_cast<uint8_t>(nbt_json_int(o, "animationMode", 0));
    st.AnimationDuration = static_cast<float>(
        o["animationSeconds"].isNull() ? 0.0 : o["animationSeconds"].asDouble());
    st.Integrity = static_cast<float>(o["integrity"].isNull() ? 100.0 : o["integrity"].asDouble());
    st.Seed      = static_cast<uint32_t>(nbt_json_int(o, "seed", 0));
    // 轴心 = 尺寸中心（FFM structure_block.go:72-76 同式）
    st.Pivot = Vec3{(static_cast<float>(st.Size.x) - 1.0f) / 2.0f,
                    (static_cast<float>(st.Size.y) - 1.0f) / 2.0f,
                    (static_cast<float>(st.Size.z) - 1.0f) / 2.0f};

    if (conn->WritePacket(pkt) < 0) {
        return json_error_result("write StructureBlockUpdate failed (connection closed)");
    }
    Json::Value root(Json::objectValue);
    root["success"] = true;
    return strdup_alloc(json_to_compact_string(root));
}

// 讲台：LecternUpdate(125)
char* NeoUpdateLectern(int64_t x, int64_t y, int64_t z, int32_t page, int32_t page_count)
{
    std::shared_ptr<ConnectInstance> conn = g_connection_snapshot();
    if (!conn) return json_error_result("not connected");

    LecternUpdate pkt;
    pkt.Page      = static_cast<uint8_t>(std::max(0, std::min(255, page)));
    pkt.PageCount = static_cast<uint8_t>(std::max(0, std::min(255, page_count)));
    pkt.Position  = BlockPos{static_cast<int32_t>(x), static_cast<int32_t>(y),
                             static_cast<int32_t>(z)};
    if (conn->WritePacket(pkt) < 0) {
        return json_error_result("write LecternUpdate failed (connection closed)");
    }
    Json::Value root(Json::objectValue);
    root["success"] = true;
    return strdup_alloc(json_to_compact_string(root));
}

// 合成器槽位：PlayerToggleCrafterSlotRequest(306)
char* NeoToggleCrafterSlot(int64_t x, int64_t y, int64_t z, int32_t slot, int32_t disabled)
{
    if (slot < 0 || slot > 8) return json_error_result("slot must be in 0..8");

    std::shared_ptr<ConnectInstance> conn = g_connection_snapshot();
    if (!conn) return json_error_result("not connected");

    PlayerToggleCrafterSlotRequest pkt;
    pkt.PosX     = static_cast<int32_t>(x);
    pkt.PosY     = static_cast<int32_t>(y);
    pkt.PosZ     = static_cast<int32_t>(z);
    pkt.Slot     = static_cast<uint8_t>(slot);
    pkt.Disabled = (disabled != 0);
    if (conn->WritePacket(pkt) < 0) {
        return json_error_result("write PlayerToggleCrafterSlotRequest failed (connection closed)");
    }
    Json::Value root(Json::objectValue);
    root["success"] = true;
    return strdup_alloc(json_to_compact_string(root));
}

// 容器内容：`replaceitem block <pos> slot.container <n> <name> <count> <damage>`
// （FFM game_interface/replaceitem.go:141 的 ReplaceitemInContainerAsync 同式）
char* NeoWriteContainerItems(int64_t x, int64_t y, int64_t z, const char* items_json)
{
    if (!items_json || !*items_json) return json_error_result("items_json is required");

    std::shared_ptr<ConnectInstance> conn = g_connection_snapshot();
    if (!conn) return json_error_result("not connected");

    Json::Value items;
    {
        Json::CharReaderBuilder b;
        b["collectComments"] = false;
        std::string errs;
        Json::String s = items_json;
        std::unique_ptr<Json::CharReader> r(b.newCharReader());
        if (!r->parse(s.data(), s.data() + s.size(), &items, &errs) || !items.isArray()) {
            return json_error_result("items_json must be a JSON array: " + errs);
        }
    }

    const std::string base = "replaceitem block " + std::to_string(x) + " " +
                             std::to_string(y) + " " + std::to_string(z) + " slot.container ";

    int sent = 0;
    for (Json::ArrayIndex i = 0; i < items.size(); ++i) {
        const Json::Value& it = items[i];
        if (!it.isObject()) {
            return json_error_result("items[" + std::to_string(i) + "] must be an object");
        }
        const int64_t slot = nbt_json_int(it, "slot", nbt_json_int(it, "Slot", -1));
        if (slot < 0) {
            return json_error_result("items[" + std::to_string(i) + "]: slot is required");
        }
        const std::string name = it["name"].isString() ? it["name"].asString()
                                : (it["Name"].isString() ? it["Name"].asString() : std::string());
        if (name.empty()) {
            return json_error_result("items[" + std::to_string(i) + "]: name is required");
        }
        const int64_t count  = nbt_json_int(it, "count", nbt_json_int(it, "Count", 1));
        const int64_t damage = nbt_json_int(it, "damage", nbt_json_int(it, "Damage", 0));

        std::string cmd = base + std::to_string(slot) + " " + name + " " +
                          std::to_string(count) + " " + std::to_string(damage);
        send_command_need_response(cmd.c_str(), "", CommandOriginType::Player);
        ++sent;
    }

    Json::Value root(Json::objectValue);
    root["success"] = true;
    root["sent"]    = sent;
    return strdup_alloc(json_to_compact_string(root));
}

// 十类方块的 schema 查询（Python 侧自检/提示用）
char* NeoBlockNbtSchema(const char* block_name)
{
    if (!block_name || !*block_name) return json_error_result("block_name is required");

    const blocknbt::Kind kind = blocknbt::KindOf(block_name);
    const char* id = blocknbt::BlockEntityIdOf(block_name);

    Json::Value root(Json::objectValue);
    root["block_name"] = block_name;
    root["supported"]  = (kind != blocknbt::Kind::Unknown);
    root["kind"]       = blocknbt::KindName(kind);
    root["entity_id"]  = id ? Json::Value(id) : Json::Value();

    size_t n = 0;
    const blocknbt::FieldSpec* fields = id ? blocknbt::FieldsOfEntityId(id, n) : nullptr;
    Json::Value arr(Json::arrayValue);
    for (size_t i = 0; i < n; ++i) {
        Json::Value f(Json::objectValue);
        f["name"] = fields[i].Name;
        switch (fields[i].Type) {
        case blocknbt::FieldType::Byte:   f["type"] = "byte";   break;
        case blocknbt::FieldType::Short:  f["type"] = "short";  break;
        case blocknbt::FieldType::Int:    f["type"] = "int";    break;
        case blocknbt::FieldType::Int64:  f["type"] = "long";   break;
        case blocknbt::FieldType::Float:  f["type"] = "float";  break;
        case blocknbt::FieldType::Double: f["type"] = "double"; break;
        case blocknbt::FieldType::String: f["type"] = "string"; break;
        }
        arr.append(f);
    }
    root["scalar_fields"] = arr;
    return strdup_alloc(json_to_compact_string(root));
}

// 一站式：setblock 放方块 -> 按类别选包写 NBT -> 可选 M47 回读校验
char* NeoPlaceNbtBlock(int64_t x, int64_t y, int64_t z,
                       const char* block_name, const char* block_states,
                       const char* nbt_json, int32_t verify, int32_t timeout_ms)
{
    if (!block_name || !*block_name) return json_error_result("block_name is required");

    std::shared_ptr<ConnectInstance> conn = g_connection_snapshot();
    if (!conn) return json_error_result("not connected");

    const std::string name(block_name);
    const blocknbt::Kind kind = blocknbt::KindOf(name);
    if (kind == blocknbt::Kind::Unknown) {
        return json_error_result("unsupported block (no block entity): " + name);
    }

    // 1) setblock（用去前缀名，与上游 SetBlock 一致）
    std::string shortName = name;
    if (shortName.rfind("minecraft:", 0) == 0) shortName.erase(0, 10);
    std::string cmd = "setblock " + std::to_string(x) + " " + std::to_string(y) + " " +
                      std::to_string(z) + " " + shortName;
    if (block_states && *block_states) { cmd += " "; cmd += block_states; }
    const int cmdRc = send_command_need_response(cmd.c_str(), "", CommandOriginType::Player);
    if (cmdRc != 0) {
        // 命令根本没入队（背压超时/已断开/超长）：后面的 NBT 写进一个不存在的方块
        // 只会得到一条"success"的假象。直接失败，让上层重试整条。
        return json_error_result(cmdRc == -2
            ? "setblock command too long (rejected locally)"
            : "setblock command not delivered (connection lost or send buffer full)");
    }
    // 等 setblock 在本地方块缓存里真正生效，而不是固定睡 80ms。
    {
        uint32_t wantHash = 0;
        const bool haveWant = TryGetBlockRuntimeIDByNameAndStates(name.c_str(),
            (block_states && *block_states) ? block_states : "{}", wantHash);
        const bool landed = haveWant
            && SubChunkClient::WaitCachedBlock(static_cast<int>(x), static_cast<int>(y),
                                               static_cast<int>(z), wantHash, 500);
        // 没确认落地也继续写 NBT：服务端可能只是没把这一格推回本地缓存（视距边缘），
        // 而 setblock 确实成功了。这与原实现"盲等 80ms 后照写"的行为等价，但快得多。
        (void)landed;
    }

    // 2) 按类别写 NBT
    Json::Value nbtObj(Json::objectValue);
    if (nbt_json && *nbt_json) {
        Json::CharReaderBuilder b;
        b["collectComments"] = false;
        std::string errs;
        Json::String s = nbt_json;
        std::unique_ptr<Json::CharReader> r(b.newCharReader());
        if (!r->parse(s.data(), s.data() + s.size(), &nbtObj, &errs) || !nbtObj.isObject()) {
            return json_error_result("nbt_json must be a JSON object: " + errs);
        }
    }

    const BlockPos pos{static_cast<int32_t>(x), static_cast<int32_t>(y), static_cast<int32_t>(z)};

    switch (kind) {
    case blocknbt::Kind::CommandBlock: {
        // 命令方块走**专用包**（78）。FFM 的 command_block.go 用的就是它，
        // 且它能把 Command/Name/TickDelay/模式 一次写全 —— 这些正是命令方块 NBT 的全部可写字段。
        uint32_t mode = CommandBlockModeImpulse;
        if (shortName == "repeating_command_block")  mode = CommandBlockModeRepeating;
        else if (shortName == "chain_command_block") mode = CommandBlockModeChain;

        CommandBlockUpdate upd;
        upd.Block             = true;
        upd.Position          = pos;
        upd.Mode              = mode;
        upd.NeedsRedstone     = (nbt_json_int(nbtObj, "auto", 1) == 0);
        upd.Conditional       = (nbt_json_int(nbtObj, "conditionalMode",
                                              nbt_json_int(nbtObj, "LPCondionalMode", 0)) != 0);
        upd.Command           = nbt_json_str(nbtObj, "Command", "");
        upd.Name              = nbt_json_str(nbtObj, "CustomName", "");
        upd.FilteredName      = upd.Name;
        upd.ShouldTrackOutput = (nbt_json_int(nbtObj, "TrackOutput", 1) != 0);
        upd.TickDelay         = static_cast<uint32_t>(
            std::max<int64_t>(0, nbt_json_int(nbtObj, "TickDelay", 0)));
        upd.ExecuteOnFirstTick = (nbt_json_int(nbtObj, "ExecuteOnFirstTick", 0) != 0);
        if (conn->WritePacket(upd) < 0) return json_error_result("write CommandBlockUpdate failed");
        break;
    }
    case blocknbt::Kind::StructureBlock: {
        // 复用上面的实现；把参数组装回契约再走一遍会丢精度，这里直接内联同一段逻辑
        char* sub = NeoUpdateStructureBlock(x, y, z, nbt_json ? nbt_json : "{}");
        const bool ok = sub && strstr(sub, "\"success\":true") != nullptr;
        if (sub) FreeMem(sub);
        if (!ok) return json_error_result("write StructureBlockUpdate failed");
        break;
    }
    case blocknbt::Kind::Lectern: {
        // 讲台的书是容器内容（slot 0），页码走 LecternUpdate(125)
        if (nbt_json && *nbt_json) {
            char* sub = NeoWriteBlockActorNbt(x, y, z, name.c_str(), nbt_json);
            if (sub) FreeMem(sub);
        }
        break;
    }
    case blocknbt::Kind::Crafter: {
        // 合成器：NBT 只有 disabled_slots 是「包可达」的，且它必须**逐槽**发 306
        // （FFM nbt_block/crafter.go:75-89 同式：按位掩码展开 9 次）
        if (nbt_json && *nbt_json) {
            const int64_t mask = nbt_json_int(nbtObj, "disabled_slots", 0);
            for (int i = 0; i < 9; ++i) {
                if ((mask & (int64_t(1) << i)) == 0) continue;
                PlayerToggleCrafterSlotRequest pkt;
                pkt.PosX = pos.x; pkt.PosY = pos.y; pkt.PosZ = pos.z;
                pkt.Slot = static_cast<uint8_t>(i);
                pkt.Disabled = true;
                conn->WritePacket(pkt);
            }
        }
        break;
    }
    default: {
        // 其余类别（告示牌 / 容器 / 展示框 / 旗帜 / 唱片机 / 酿造台）统一走通用路径 56
        if (nbt_json && *nbt_json) {
            char* sub = NeoWriteBlockActorNbt(x, y, z, name.c_str(), nbt_json);
            const bool ok = sub && strstr(sub, "\"success\":true") != nullptr;
            if (sub) FreeMem(sub);
            if (!ok) return json_error_result("write BlockActorData failed");
        }
        break;
    }
    }

    // 3) 可选回读校验（M47）
    Json::Value root(Json::objectValue);
    root["success"] = true;
    if (verify != 0) {
        DecodedStructure decoded;
        std::string err;
        if (!StructureRequestManager::Request(
                conn.get(), StructureRequestManager::MakeUniqueName(), pos, BlockPos{1, 1, 1},
                NeoGetLocalPlayerUniqueId(), decoded, err, timeout_ms)) {
            root["success"]  = false;
            root["verified"] = false;
            root["error"]    = "readback failed: " + err;
            return strdup_alloc(json_to_compact_string(root));
        }
        const DecodedStructure::BlockEntity* be = decoded.FindBlockEntity(pos.x, pos.y, pos.z);
        if (!be) {
            root["success"]  = false;
            root["verified"] = false;
            root["error"]    = "readback: no block entity at target position";
            return strdup_alloc(json_to_compact_string(root));
        }
        // 逐字段比对：id 必须相等；传入的每个**标量**字段必须读回同值
        const std::string wantId = blocknbt::BlockEntityIdOf(name) ? blocknbt::BlockEntityIdOf(name) : "";
        Json::Value mismatches(Json::arrayValue);
        if (!wantId.empty() && be->GetString("id") != wantId) {
            mismatches.append(std::string("id: want ") + wantId + ", got " + be->GetString("id"));
        }
        for (auto it = nbtObj.begin(); it != nbtObj.end(); ++it) {
            if (!it->isBool() && !it->isIntegral() && !it->isInt64() && !it->isUInt64() &&
                !it->isDouble() && !it->isString()) {
                continue;   // 复合/数组字段不做逐字段比对（服务端会规范化）
            }
            const std::string got = be->GetString(it.name());
            const std::string want =
                it->isString() ? it->asString() : json_to_compact_string(*it);
            // ⚠ 必须把「读不到」也当成不匹配。
            if (got != want) {
                mismatches.append(it.name() + ": want " + want + ", got " +
                                  (got.empty() ? std::string("<missing>") : got));
            }
        }
        root["verified"] = mismatches.empty();
        if (!mismatches.empty()) {
            root["success"] = false;
            root["mismatches"] = mismatches;
        }
        root["readback"] = nbt_tag_to_json(be->nbt, 0);
    }

    return strdup_alloc(json_to_compact_string(root));
}

//  监听开关

// g_playerChangeQueue（无读端）与拉式事件队列。逐条玩家进出由 engine 的
// on_player_list 事件统一承载（CallbackManager::onPlayerList 已推送）。

void ListenChat(void) {
    std::lock_guard<std::mutex> lk(g_neoMutex);
    g_listenChat = true;
}

// 唯一出口是 g_omegaEvents）。命令方块输出的识别（来源名以 §r 结尾 + whisper 类型）
// 可由 Python 侧从 on_text 事件的 type/source 自行判定。

//  内存释放

void FreeMem(void* address) {
    if (address) free(address);
}

//  区块 NBT 转换
// 契约：neo_conn.py 的 TranslateChunkNBT(CBytes, CInt) -> {CBytes bs; CInt length}
// （完整说明见 _comment_backup 同名文件）
NEOTranslateChunkNBTReturn TranslateChunkNBT(const uint8_t* nbt, int32_t nbt_len) {
    const NEOBytesReturn empty{nullptr, 0};
    if (!nbt || nbt_len <= 0) return empty;

    SubChunkCodec::Chunk chunk;
    if (!SubChunkCodec::Decode(nbt, static_cast<size_t>(nbt_len), chunk)) {
        LOG(LOG_WARN, "[NeoLib] TranslateChunkNBT: undecodable subchunk payload, size=", nbt_len);
        return empty;
    }

    std::vector<uint8_t> out;
    SubChunkCodec::Encode(chunk, out);
    return bytes_return(out);
}

//  其它玩家查询辅助

char* PlayerUUID(const char* uuidStr) {
    if (!uuidStr || !*uuidStr) return nullptr;
    std::lock_guard<std::mutex> lk(g_neoMutex);
    PlayerRec* r = findPlayerLocked(uuidStr);
    return r ? strdup_alloc(r->uuid) : nullptr;
}

char* PlayerXUID(const char* uuidStr) {
    if (!uuidStr || !*uuidStr) return nullptr;
    std::lock_guard<std::mutex> lk(g_neoMutex);
    PlayerRec* r = findPlayerLocked(uuidStr);
    return r ? strdup_alloc(r->xuid) : nullptr;
}

//  游戏状态 / 位置 / 实体

// 服务端下发的玩家网络坐标是「眼睛高度」（见 entity_feet_y 处的说明）：
// 内部状态保持原样（出站 PlayerAuthInput 必须与客户端一致），对外查询换算成脚位。

char* GetPlayerPos(void) {
    // ★ 锁内只拷标量，锁外格式化。
    double x, y, z;
    int dim;
    {
        std::lock_guard<std::mutex> lk(g_neoMutex);
        if (!g_local.valid) return nullptr;
        x = g_local.x; y = eye_to_feet(g_local.y); z = g_local.z; dim = g_local.dimension;
    }
    return strdup_alloc(fmt("{\"x\":%s,\"y\":%s,\"z\":%s,\"dimension\":%d}",
                            jnum(x).c_str(), jnum(y).c_str(), jnum(z).c_str(), dim));
}

char* GetPlayerRot(void) {
    std::lock_guard<std::mutex> lk(g_neoMutex);
    if (!g_local.valid) return nullptr;
    // x/y/z 必须是真实坐标：td_parse_pos_json_to_tuple 只读前三个字段，
    // 早期实现把 (yaw,pitch,0) 塞进 x/y/z，插件据此算出的「位置」其实是朝向。
    // 朝向另以 yaw/pitch/head_yaw 显式给出。
    return strdup_alloc(fmt("{\"x\":%s,\"y\":%s,\"z\":%s,\"yaw\":%s,\"pitch\":%s,\"head_yaw\":%s}",
                            jnum(g_local.x).c_str(), jnum(eye_to_feet(g_local.y)).c_str(),
                            jnum(g_local.z).c_str(),
                            jnum(g_local.yaw).c_str(), jnum(g_local.pitch).c_str(),
                            jnum(g_local.head_yaw).c_str()));
}

double GetPlayerYaw(void) {
    std::lock_guard<std::mutex> lk(g_neoMutex);
    return g_local.yaw;
}

double GetPlayerPitch(void) {
    std::lock_guard<std::mutex> lk(g_neoMutex);
    return g_local.pitch;
}

int32_t GetPlayerOnGround(void) {
    std::lock_guard<std::mutex> lk(g_neoMutex);
    return (g_local.flags & LF_ON_GROUND) ? 1 : 0;
}

int32_t GetPlayerIsCreative(void) {
    std::lock_guard<std::mutex> lk(g_neoMutex);
    return (g_local.flags & LF_CREATIVE) ? 1 : 0;
}

int32_t GetPlayerIsSneaking(void) {
    std::lock_guard<std::mutex> lk(g_neoMutex);
    return (g_local.flags & LF_SNEAKING) ? 1 : 0;
}

int32_t GetPlayerIsSprinting(void) {
    std::lock_guard<std::mutex> lk(g_neoMutex);
    return (g_local.flags & LF_SPRINTING) ? 1 : 0;
}

double GetPlayerHealth(void) {
    std::lock_guard<std::mutex> lk(g_neoMutex);
    return g_local.health;
}

int32_t GetPlayerAir(void) {
    std::lock_guard<std::mutex> lk(g_neoMutex);
    return g_local.air;
}

int32_t GetClientVersion(void) {
    std::lock_guard<std::mutex> lk(g_neoMutex);
    return g_local.client_version;
}

// 服务端实时 TPS（高精度）：写入侧由 CallbackManager::onIDSetTime 在接收线程调用。
namespace {
    struct TpsSample {
        double  realSec;    // 相对窗口 epoch 的到达时刻（秒）
        int64_t tick;       // 服务端刻计数
        double  instant;    // 与上一样本间的单间隔 TPS（无效=0）
    };
    constexpr double kTpsWindowSec = 1.0;   // 滑动窗口长度：1 秒
    // TPS 上限钳位：40（= MSPT 下限 25ms）。
    constexpr double kTpsCeiling = 40.0;

    constexpr int    kTpsAvgCount = 3;
    constexpr double kTpsAvgSpanSec[kTpsAvgCount] = { 60.0, 300.0, 600.0 };
    constexpr double kTpsAvgMaxSec = 600.0;   // 只保留 10 分钟历史

    // TPS 采样历史与长窗口结果。全部受 g_neoMutex 保护
    // （写入侧 = 接收线程，读取侧 = 任意 Python / 命令行线程）。
    struct TpsHistory {
        bool                                  hasBaseline = false;
        std::chrono::steady_clock::time_point epoch;
        std::deque<TpsSample>                 samples;        // realSec 单调不减
        NeoTpsWindowAvg                       avg[kTpsAvgCount];
        double                                avgComputedSec = -1.0;  // 上次长窗口重算时刻
    };
    TpsHistory g_tps;

    // 取「最后一个 realSec <= boundary 的样本」索引；无则 -1。
    int lastSampleAtOrBefore(const std::deque<TpsSample>& s, double boundary) {
        size_t lo = 0, hi = s.size();
        while (lo < hi) {
            const size_t mid = lo + (hi - lo) / 2;
            if (s[mid].realSec <= boundary) lo = mid + 1;
            else hi = mid;
        }
        return lo == 0 ? -1 : static_cast<int>(lo - 1);
    }
}

void NeoPushServerTickSample(int32_t server_tick) {
    std::lock_guard<std::mutex> lk(g_neoMutex);
    using clock = std::chrono::steady_clock;

    const auto now = clock::now();

    // 重置基线 / 历史：首包，或服务端重启 / 刻计数回绕（见下）。
    // 报告字段保持上一次有效值（与旧实现「丢弃本次样本」语义一致）。
    auto resetHistory = [&]() {
        g_tps.epoch = now;
        g_tps.samples.clear();
        g_tps.samples.push_back({0.0, server_tick, 0.0});
        g_tps.hasBaseline = true;
        g_tps.avgComputedSec = -1.0;
        for (int i = 0; i < kTpsAvgCount; ++i) g_tps.avg[i] = NeoTpsWindowAvg{};
    };

    if (!g_tps.hasBaseline) {
        // 首包仅建立基线（否则 Δ时间≈0 算出巨大垃圾值）
        resetHistory();
        return;
    }

    const double     realSec = std::chrono::duration<double>(now - g_tps.epoch).count();
    const TpsSample& prev    = g_tps.samples.back();
    const double     dt      = realSec - prev.realSec;
    const int64_t    dtk     = static_cast<int64_t>(server_tick) - prev.tick;

    if (dtk <= 0) {
        // 服务端重启 / 刻计数回绕：窗口刻度已不同源，重置基线与历史。
        resetHistory();
        return;
    }

    // instant：单间隔（同一毫秒两包时 dt=0 ⇒ 0，不参与 min/max）
    const double instant = (dt > 0.0)
        ? std::min(kTpsCeiling, static_cast<double>(dtk) / dt) : 0.0;
    g_tps.samples.push_back({realSec, server_tick, instant});

    // 修剪：只保留最近 kTpsAvgMaxSec（10 分钟）的样本，使内存有界
    //（20 包/秒 × 600 秒 ≈ 1.2 万样本 ≈ 192 KB）。
    while (g_tps.samples.size() > 2
           && g_tps.samples.front().realSec < realSec - kTpsAvgMaxSec) {
        g_tps.samples.pop_front();
    }

    // window：整个 1 秒窗口首尾相除（高精度主值）。
    // 锚点 = 最后一个不晚于 now-1s 的样本；历史不足 1 秒时退回最早样本，
    // 使「第 2 个样本起即可算出」的就绪时机与旧实现一致。
    {
        int a = lastSampleAtOrBefore(g_tps.samples, realSec - kTpsWindowSec);
        if (a < 0 && g_tps.samples.size() >= 2) a = 0;
        if (a >= 0 && a < static_cast<int>(g_tps.samples.size()) - 1) {
            const TpsSample& base = g_tps.samples[a];
            const double     span = realSec - base.realSec;
            if (span > 0.0) {
                const double window = std::min(
                    kTpsCeiling,
                    static_cast<double>(static_cast<int64_t>(server_tick) - base.tick) / span);
                if (!g_local.tps_ready) g_local.tps_ewma = window;   // 首值直接落，不从 0 爬
                else g_local.tps_ewma += (window - g_local.tps_ewma) / 8.0;
                g_local.tps_window = window;
                g_local.tps_ready = true;
            }
        }
    }
    g_local.tps_instant = instant;

    // min/max：1 秒窗口内有效 instant 的极值。从尾部倒扫，越过 1 秒即停
    //（样本数 ~20，开销可忽略）。
    {
        double mn = 0.0, mx = 0.0;
        for (size_t i = g_tps.samples.size(); i-- > 0;) {
            const TpsSample& s = g_tps.samples[i];
            if (realSec - s.realSec > kTpsWindowSec) break;
            if (s.instant <= 0.0) continue;
            if (mn == 0.0 || s.instant < mn) mn = s.instant;
            if (s.instant > mx) mx = s.instant;
        }
        g_local.tps_min = mn;
        g_local.tps_max = mx;
    }

    // 长窗口平均（1 / 5 / 10 分钟）：量级是分钟，变化极慢，无需每包重算 ——
    // 距上次重算 >= 1 秒才刷新一次，把每包 O(样本数) 的锚点扫描降到每秒一次。
    if (g_tps.avgComputedSec < 0.0 || realSec - g_tps.avgComputedSec >= 1.0) {
        g_tps.avgComputedSec = realSec;
        for (int w = 0; w < kTpsAvgCount; ++w) {
            NeoTpsWindowAvg& out = g_tps.avg[w];
            out = NeoTpsWindowAvg{};
            const double spanSec = kTpsAvgSpanSec[w];
            // 就绪条件：采样跨度已覆盖整个窗口（否则数值无意义）。
            if (realSec - g_tps.samples.front().realSec < spanSec) continue;
            const int a = lastSampleAtOrBefore(g_tps.samples, realSec - spanSec);
            if (a < 0 || a >= static_cast<int>(g_tps.samples.size()) - 1) continue;
            const TpsSample& base = g_tps.samples[a];
            const double     span = realSec - base.realSec;
            if (span <= 0.0) continue;
            const double tps = std::min(
                kTpsCeiling,
                static_cast<double>(static_cast<int64_t>(server_tick) - base.tick) / span);
            out.ready = true;
            out.tps   = tps;
            out.mspt  = (tps > 0.0) ? (1000.0 / tps) : -1.0;
        }
    }
}

void NeoGetServerTpsReport(NeoServerTpsReport& out) {
    std::lock_guard<std::mutex> lk(g_neoMutex);
    out.ready   = g_local.tps_ready;
    out.instant = g_local.tps_instant;
    out.window  = g_local.tps_window;
    out.ewma    = g_local.tps_ewma;
    out.min     = g_local.tps_min;
    out.max     = g_local.tps_max;
    out.avg_1m  = g_tps.avg[0];
    out.avg_5m  = g_tps.avg[1];
    out.avg_10m = g_tps.avg[2];
}

double NeoGetServerTps(void) {
    std::lock_guard<std::mutex> lk(g_neoMutex);
    return g_local.tps_window;
}

// 服务端 MSPT = 1000 / 窗口TPS。TPS <= 0（窗口未算出）时返回 -1.0 表示「未完成计算」。
// 不返回 0：0 会被当成「服务端每刻 0ms」。见 NeoLib.h 的语义说明。
double NeoGetServerMspt(void) {
    std::lock_guard<std::mutex> lk(g_neoMutex);
    const double tps = g_local.tps_window;
    if (tps <= 0.0) return -1.0;
    return 1000.0 / tps;
}

int32_t GetClientRuntimeID(void) {
    std::lock_guard<std::mutex> lk(g_neoMutex);
    return (int32_t)g_local.entity_runtime_id;
}

char* GetClientEntityUniqueID(void) {
    std::lock_guard<std::mutex> lk(g_neoMutex);
    if (g_local.entity_unique_id == 0) return nullptr;
    return strdup_alloc(fmt("%lld", (long long)g_local.entity_unique_id));
}

int32_t GetClientGameMode(void) {
    std::lock_guard<std::mutex> lk(g_neoMutex);
    return g_local.game_mode;
}

int32_t GetClientIsFlying(void) {
    std::lock_guard<std::mutex> lk(g_neoMutex);
    return (g_local.flags & LF_FLYING) ? 1 : 0;
}

// 本地玩家是否具备 OP（命令权限）。
int32_t GetClientIsOp(void) {
    std::lock_guard<std::mutex> lk(g_neoMutex);
    if (!(g_local.flags & LF_OPERATOR_SEEN)) return -1;
    return (g_local.flags & LF_OPERATOR) ? 1 : 0;
}

// 本地玩家当前维度（0=主世界，1=下界，2=末地）。数据源 = ChangeDimension(61) /
// StartGame 经 NeoSetLocalPlayerPos 写入的 g_local.dimension。
int32_t GetClientDimension(void) {
    std::lock_guard<std::mutex> lk(g_neoMutex);
    return g_local.dimension;
}

char* GetGameSetting(const char* key) {
    return GetSettingFromServer(key);
}

char* GetSettingFromServer(const char* key) {
    if (!key || !*key) return nullptr;
    std::lock_guard<std::mutex> lk(g_neoMutex);
    auto it = g_settings.find(key);
    return (it == g_settings.end()) ? nullptr : strdup_alloc(it->second);
}

// ---- 实体查询 ----

char* GetEntityPos(int64_t entity_unique_id) {
    std::lock_guard<std::mutex> lk(g_neoMutex);
    auto it = g_entities.find(entity_unique_id);
    if (it == g_entities.end()) {
        // 机器人自己不在实体表：StartGame 只写 g_local，没有自己的 AddPlayer 条目。
        // 不回落时 getPosXYZ(bot_name) 恒返回 None，插件据此判定机器人未就绪。
        if (entity_unique_id != 0 && entity_unique_id == g_local.entity_unique_id && g_local.valid) {
    return strdup_alloc(fmt("{\"x\":%s,\"y\":%s,\"z\":%s,\"dimension\":%d}",
                                    jnum(g_local.x).c_str(), jnum(eye_to_feet(g_local.y)).c_str(),
                                    jnum(g_local.z).c_str(), g_local.dimension));
        }
        return nullptr;
    }
    return strdup_alloc(fmt("{\"x\":%s,\"y\":%s,\"z\":%s,\"dimension\":%d}",
                            jnum(it->second.x).c_str(), jnum(entity_feet_y(it->second)).c_str(),
                            jnum(it->second.z).c_str(), g_local.dimension));
}

char* GetEntityRot(int64_t entity_unique_id) {
    std::lock_guard<std::mutex> lk(g_neoMutex);
    auto it = g_entities.find(entity_unique_id);
    if (it == g_entities.end()) {
        // 与 GetEntityPos 同源回落：机器人的朝向只存在于 g_local。
        if (entity_unique_id != 0 && entity_unique_id == g_local.entity_unique_id && g_local.valid) {
            return strdup_alloc(fmt("{\"x\":%s,\"y\":%s,\"z\":%s,\"yaw\":%s,\"pitch\":%s}",
                                    jnum(g_local.x).c_str(), jnum(eye_to_feet(g_local.y)).c_str(),
                                    jnum(g_local.z).c_str(),
                                    jnum(g_local.yaw).c_str(), jnum(g_local.pitch).c_str()));
        }
        return nullptr;
    }
    // x/y/z 必须是真实坐标：旧实现把 (yaw,pitch,0) 塞进 x/y/z（与 GetPlayerRot 曾有的
    // 同类缺陷一致），调用方做坐标运算会得到朝向数值。
    return strdup_alloc(fmt("{\"x\":%s,\"y\":%s,\"z\":%s,\"yaw\":%s,\"pitch\":%s}",
                            jnum(it->second.x).c_str(), jnum(entity_feet_y(it->second)).c_str(),
                            jnum(it->second.z).c_str(),
                            jnum(it->second.yaw).c_str(), jnum(it->second.pitch).c_str()));
}

double GetEntityHP(int64_t entity_unique_id) {
    std::lock_guard<std::mutex> lk(g_neoMutex);
    auto it = g_entities.find(entity_unique_id);
    return (it == g_entities.end()) ? 0.0 : it->second.hp;
}

// 实体存活时长（秒）。数据源 = 实体首次进入 g_entities 时打的 steady 时间戳
int32_t GetEntityLif(int64_t entity_unique_id) {
    std::lock_guard<std::mutex> lk(g_neoMutex);
    auto it = g_entities.find(entity_unique_id);
    if (it == g_entities.end() || it->second.spawn_steady <= 0.0) return 0;
    const double life = steady_seconds_now() - it->second.spawn_steady;
    if (!(life > 0.0)) return 0;                       // 含 NaN 防护：!(x>0) 同时挡掉 NaN
    if (life >= 2147483647.0) return 2147483647;
    return (int32_t)life;
}

char* GetEntityUniqueID(int32_t runtime_id) {
    std::lock_guard<std::mutex> lk(g_neoMutex);
    auto it = g_entityUidByRuntimeId.find((int64_t)runtime_id);
    if (it == g_entityUidByRuntimeId.end()) return nullptr;
    return strdup_alloc(fmt("%lld", (long long)it->second));
}

int32_t GetEntityRuntimeIDByUUID(const char* entity_unique_id) {
    if (!entity_unique_id || !*entity_unique_id) return 0;
    std::lock_guard<std::mutex> lk(g_neoMutex);

    // 参数可能是「实体唯一 ID 的十进制字符串」，也可能是玩家 uuid/name。
    // 先按纯数字解析，失败再按玩家名/uuid 解析。
    bool all_digits = true;
    for (const char* p = entity_unique_id; *p; ++p) {
        if (*p < '0' || *p > '9') { all_digits = false; break; }
    }
    int64_t uid = 0;
    if (all_digits) {
        uid = (int64_t)strtoll(entity_unique_id, nullptr, 10);
    } else {
        PlayerRec* r = findPlayerLocked(entity_unique_id);
        if (r) uid = r->entity_unique_id;
    }
    if (uid == 0) return 0;
    auto it = g_entities.find(uid);
    if (it == g_entities.end()) return 0;
    // ⚠ 返回值类型是 int32_t（对外契约已固定），而服务端的 runtime id 是 varint64。
    const int64_t rid = it->second.runtime_id;
    if (rid < 0 || rid > 0x7FFFFFFF) return 0;
    return (int32_t)rid;
}

//  Python 侧辅助

void neo_complete_command_output(const char* retrieverID, const char* cmd_output_json) {
    // retrieverID = 命令的 RandomUUID，用于让上层按 retriever 匹配回调
    NeoPushCommandOutput(retrieverID ? retrieverID : "", 1u,
                         cmd_output_json ? cmd_output_json : "[]");
}

} // extern "C"

//  包名 <-> ID 映射表（数据源：PacketBase.h）
//  仅收录 PacketBase.h 中明确给出数值的项。
namespace {
const char* const kPacketNameIdJsonBody =
    "\"Login\":1,\"PlayStatus\":2,\"ServerToClientHandshake\":3,\"ClientToServerHandshake\":4,"
    "\"Disconnect\":5,\"ResourcePacksInfo\":6,\"ResourcePackStack\":7,\"ResourcePackClientResponse\":8,"
    "\"Text\":9,\"SetTime\":10,\"StartGame\":11,\"AddPlayer\":12,\"AddActor\":13,\"RemoveActor\":14,"
    "\"AddItemActor\":15,\"TakeItemActor\":17,\"MoveActorAbsolute\":18,\"MovePlayer\":19,"
    "\"PassengerJump\":20,\"UpdateBlock\":21,\"AddPainting\":22,\"TickSync\":23,"
    "\"LevelSoundEventV1\":24,\"LevelEvent\":25,\"BlockEvent\":26,\"ActorEvent\":27,\"MobEffect\":28,"
    "\"UpdateAttributes\":29,\"InventoryTransaction\":30,\"MobEquipment\":31,\"MobArmourEquipment\":32,"
    "\"Interact\":33,\"BlockPickRequest\":34,\"ActorPickRequest\":35,\"PlayerAction\":36,\"HurtArmour\":38,"
    "\"SetActorData\":39,\"SetActorMotion\":40,\"SetActorLink\":41,\"SetHealth\":42,"
    "\"SetSpawnPosition\":43,\"Animate\":44,\"Respawn\":45,\"ContainerOpen\":46,\"ContainerClose\":47,"
    "\"PlayerHotBar\":48,\"InventoryContent\":49,\"InventorySlot\":50,\"ContainerSetData\":51,"
    "\"CraftingData\":52,\"CraftingEvent\":53,\"GUIDataPickItem\":54,\"AdventureSettings\":55,"
    "\"BlockActorData\":56,\"PlayerInput\":57,\"LevelChunk\":58,\"SetCommandsEnabled\":59,"
    "\"SetDifficulty\":60,\"ChangeDimension\":61,\"SetPlayerGameType\":62,\"PlayerList\":63,"
    "\"SimpleEvent\":64,\"Event\":65,\"SpawnExperienceOrb\":66,\"ClientBoundMapItemData\":67,"
    "\"MapInfoRequest\":68,\"RequestChunkRadius\":69,\"ChunkRadiusUpdated\":70,"
    "\"ItemFrameDropItem\":71,\"GameRulesChanged\":72,\"Camera\":73,\"BossEvent\":74,"
    "\"ShowCredits\":75,\"AvailableCommands\":76,\"CommandRequest\":77,\"CommandBlockUpdate\":78,"
    "\"CommandOutput\":79,\"UpdateTrade\":80,\"UpdateEquip\":81,\"ResourcePackDataInfo\":82,"
    "\"ResourcePackChunkData\":83,\"ResourcePackChunkRequest\":84,\"Transfer\":85,\"PlaySound\":86,"
    "\"StopSound\":87,\"SetTitle\":88,\"AddBehaviourTree\":89,\"StructureBlockUpdate\":90,"
    "\"ShowStoreOffer\":91,\"PurchaseReceipt\":92,\"PlayerSkin\":93,\"SubClientLogin\":94,"
    "\"AutomationClientConnect\":95,\"SetLastHurtBy\":96,\"BookEdit\":97,\"NPCRequest\":98,"
    "\"PhotoTransfer\":99,\"ModalFormRequest\":100,\"ModalFormResponse\":101,\"ServerSettingsRequest\":102,"
    "\"ServerSettingsResponse\":103,\"ShowProfile\":104,\"SetDefaultGameType\":105,\"RemoveObjective\":106,"
    "\"SetDisplayObjective\":107,\"SetScore\":108,\"LabTable\":109,\"UpdateBlockSynced\":110,"
    "\"MoveActorDelta\":111,\"SetScoreboardIdentity\":112,\"SetLocalPlayerAsInitialised\":113,"
    "\"UpdateSoftEnum\":114,\"NetworkStackLatency\":115,\"ScriptCustomEvent\":117,"
    "\"SpawnParticleEffect\":118,\"AvailableActorIdentifiers\":119,\"LevelSoundEventV2\":120,"
    "\"NetworkChunkPublisherUpdate\":121,\"BiomeDefinitionList\":122,\"LevelSoundEvent\":123,"
    "\"LevelEventGeneric\":124,\"LecternUpdate\":125,\"AddEntity\":127,\"RemoveEntity\":128,"
    "\"ClientCacheStatus\":129,\"OnScreenTextureAnimation\":130,\"MapCreateLockedCopy\":131,"
    "\"StructureTemplateDataRequest\":132,\"StructureTemplateDataResponse\":133,"
    "\"ClientCacheBlobStatus\":135,\"ClientCacheMissResponse\":136,\"EducationSettings\":137,"
    "\"Emote\":138,\"MultiPlayerSettings\":139,\"SettingsCommand\":140,\"AnvilDamage\":141,"
    "\"CompletedUsingItem\":142,\"NetworkSettings\":143,\"PlayerAuthInput\":144,\"CreativeContent\":145,"
    "\"PlayerEnchantOptions\":146,\"ItemStackRequest\":147,\"ItemStackResponse\":148,"
    "\"PlayerArmourDamage\":149,\"CodeBuilder\":150,\"UpdatePlayerGameType\":151,\"EmoteList\":152,"
    "\"PositionTrackingDBServerBroadcast\":153,\"PositionTrackingDBClientRequest\":154,"
    "\"DebugInfo\":155,\"PacketViolationWarning\":156,\"MotionPredictionHints\":157,\"AnimateEntity\":158,"
    "\"CameraShake\":159,\"PlayerFog\":160,\"CorrectPlayerMovePrediction\":161,\"ItemComponent\":162,"
    "\"FilterText\":163,\"ClientBoundDebugRenderer\":164,\"SyncActorProperty\":165,"
    "\"AddVolumeEntity\":166,\"RemoveVolumeEntity\":167,\"SimulationType\":168,\"NPCDialogue\":169,"
    "\"EducationResourceURI\":170,\"CreatePhoto\":171,\"UpdateSubChunkBlocks\":172,"
    "\"PhotoInfoRequest\":173,\"SubChunk\":174,\"SubChunkRequest\":175,"
    "\"ClientStartItemCooldown\":176,\"ScriptMessage\":177,\"CodeBuilderSource\":178,"
    "\"TickingAreasLoadStatus\":179,\"DimensionData\":180,\"AgentAction\":181,\"ChangeMobProperty\":182,"
    "\"LessonProgress\":183,\"RequestAbility\":184,\"RequestPermissions\":185,\"ToastRequest\":186,"
    "\"UpdateAbilities\":187,\"UpdateAdventureSettings\":188,\"DeathInfo\":189,\"EditorNetwork\":190,"
    "\"FeatureRegistry\":191,\"ServerStats\":192,\"RequestNetworkSettings\":193,\"GameTestRequest\":194,"
    "\"GameTestResults\":195,\"UpdateClientInputLocks\":196,\"ClientCheatAbility\":197,"
    "\"CameraPresets\":198,\"UnlockedRecipes\":199,\"PyRpc\":200,\"ChangeModel\":201,"
    "\"StoreBuySucc\":202,\"NeteaseJson\":203,\"ChangeModelTexture\":204,\"ChangeModelOffset\":205,"
    "\"ChangeModelBind\":206,\"HungerAttr\":207,\"SetDimensionLocalTime\":208,"
    "\"WithdrawFurnaceXp\":209,\"SetDimensionLocalWeather\":210,\"CustomV1\":223,\"Combine\":224,"
    "\"VConnection\":225,\"Transport\":226,\"CustomV2\":227,\"ConfirmSkin\":228,"
    "\"TransportNoCompress\":229,\"MobEffectV2\":230,\"MobBlockActorChanged\":231,"
    "\"ChangeActorMotion\":232,\"AnimateEmoteEntity\":233,\"CameraInstruction\":300,"
    "\"CompressedBiomeDefinitionList\":301,\"TrimData\":302,\"OpenSign\":303,"
    "\"AgentAnimation\":304,\"RefreshEntitlements\":305,\"PlayerToggleCrafterSlotRequest\":306,"
    // ServerboundLoadingScreen 的 ID 由 308 修正为 312（1.21.120 里 308 是 set_hud）。
    // 本表是 PacketBase.h 的镜像，必须与该宏同步改动，否则 Python 侧反查出来的 ID 是错的。
    "\"SetPlayerInventoryOptions\":307,\"ServerboundLoadingScreen\":312";

} // namespace

static const char* packet_name_id_body() { return kPacketNameIdJsonBody; }
