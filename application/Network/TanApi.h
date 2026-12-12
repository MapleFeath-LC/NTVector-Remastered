#pragma once

// 本地联机转服插件宿主（TanApi）。
// 插件目录 plugins/（与进服用的 scripts/ 隔离）：支持 <name>.py、<name>/__init__.py、
// <name>/<name>/__init__.py；以 _ 开头的跳过（可放公用模块），目录自动进 sys.path。
// 能力：send_packet / broadcast_packet / watch_packet / transfer_player / kick_player /
// send_text / broadcast_text / online_guests / get_players / log；事件注册同 engine。
// 钩子在房主 TickLoop 线程串行调用，发包/转服/踢人先入队再统一冲刷（ENABLED=False 可禁用）。

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>

class TanApi {
public:
    struct Guest {
        std::string nid;
        uint32_t player_id = 0;
    };
    struct RoomInfo {
        uint32_t room_id = 0;
        std::string host_nid;
        std::string game_version;
    };

    using SendFn = std::function<int(const std::string& nid, uint16_t packet_id,
                                     const std::vector<uint8_t>& payload)>;
    using TransferFn = std::function<int(const std::string& nid,
                                         const std::string& host, int port)>;
    using KickFn = std::function<int(const std::string& nid)>;
    using GuestsFn = std::function<std::vector<Guest>()>;
    using TextFn = std::function<int(const std::string& nid, const std::string& message)>;
    using RoomInfoFn = std::function<RoomInfo()>;
    using LogFn = std::function<void(const std::string& message)>;

    TanApi();
    ~TanApi();
    TanApi(const TanApi&) = delete;
    TanApi& operator=(const TanApi&) = delete;

    // 绑定宿主实现；必须在 LoadPlugins 之前调用。
    void Bind(SendFn send, TransferFn transfer, KickFn kick,
              GuestsFn guests, TextFn text, RoomInfoFn room, LogFn log);

    // 加载 dir 下的 *.py（首次会初始化内嵌 Python）；返回成功加载的插件数。
    size_t LoadPlugins(const std::string& dir);
    void Unload();
    size_t Count() const { return m_plugins.size(); }

    void OnRoomStart(uint32_t room_id, const std::string& host_nid);
    void OnRoomStop();

    // Tan 线程每收到一个客户端包调用一次；没订阅时只有一次原子读。
    void OnPacket(const std::string& nid, uint32_t player_id, uint32_t packet_id,
                  const uint8_t* payload, size_t size);

    // 客户端聊天（Text 包）：入队后由 TickLoop 回调插件的 on_text。
    void OnText(const std::string& nid, uint32_t player_id,
                const std::string& source_name, const std::string& message);

    // 插件给出的转服目标（Poll 周期刷新），优先级高于面板配置。
    bool CachedTarget(const std::string& nid, std::string* host, int* port) const;

    // 房主 TickLoop 周期调用：进/离房钩子、包事件、目标刷新、指令冲刷。
    void Poll();

    // 供 Python 绑定使用（插件脚本不要直接调）。
    int QueueSend(const std::string& nid, uint16_t packet_id,
                  const void* payload, size_t size);
    int QueueTransfer(const std::string& nid, const std::string& host, int port);
    int QueueKick(const std::string& nid);
    int QueueText(const std::string& nid, const std::string& message);
    void AddWatch(uint16_t packet_id);
    std::vector<Guest> SnapshotGuests();
    RoomInfo SnapshotRoom();
    void LogMessage(const std::string& message);

    // 事件注册（callback 为 PyObject*，调用方须持有 GIL）。
    void RegisterEvent(const std::string& event, void* callback);
    bool UnregisterEvent(const std::string& event, void* callback);
    bool IsEventRegistered(const std::string& event, void* callback) const;
    void TriggerEvent(const std::string& event, void* args);

private:
    struct PyPlugin {
        std::string name;
        void* globals = nullptr;   // PyObject*（模块命名空间）
        void* resolve = nullptr;
        void* on_room_start = nullptr;
        void* on_room_stop = nullptr;
        void* on_guest_join = nullptr;
        void* on_guest_leave = nullptr;
        void* on_packet = nullptr;
        void* on_text = nullptr;
        void* on_tick = nullptr;
    };
    struct SendCmd {
        std::string nid;
        uint16_t packet_id = 0;
        std::vector<uint8_t> payload;
    };
    struct MoveCmd {
        bool kick = false;
        std::string nid;
        std::string host;
        int port = 0;
    };
    struct PacketEvent {
        std::string nid;
        uint32_t player_id = 0;
        uint16_t packet_id = 0;
        std::vector<uint8_t> payload;
    };
    struct TextEvent {
        std::string nid;
        uint32_t player_id = 0;
        std::string source_name;
        std::string message;
    };
    struct TextCmd {
        std::string nid;
        std::string message;
    };
    struct EventHandler {
        std::string event;
        void* callback = nullptr;   // PyObject*，强引用
    };

    void DispatchEvent(const std::string& event, void* args);
    void RefreshTargets(const std::vector<Guest>& guests);
    void FlushCommands();

    SendFn m_send;
    TransferFn m_transfer;
    KickFn m_kick;
    GuestsFn m_guests;
    TextFn m_text;
    RoomInfoFn m_room;
    LogFn m_log;

    std::vector<PyPlugin> m_plugins;   // 只在 Load/Unload 与 TickLoop 线程访问
    std::vector<EventHandler> m_handlers;   // register() 注册的回调（GIL 下访问）

    mutable std::mutex m_mutex;              // 保护下面的队列/订阅/缓存
    std::set<uint16_t> m_watched;            // 插件订阅的客户端包 ID
    std::deque<PacketEvent> m_events;        // 待派发的客户端包
    std::deque<TextEvent> m_texts;           // 待派发的客户端聊天
    std::deque<TextCmd> m_text_cmds;         // 待下发的系统消息
    std::deque<SendCmd> m_sends;             // 待下发的原始包
    std::deque<MoveCmd> m_moves;             // 待执行的转服/踢出
    std::map<std::string, std::pair<std::string, int>> m_targets;   // nid -> 插件目标
    std::map<std::string, uint32_t> m_seen_guests;                  // 上一轮在线玩家
    std::atomic<bool> m_watch_active{ false };
    std::chrono::steady_clock::time_point m_last_tick = std::chrono::steady_clock::now();
};
