#pragma once
// AI command (ExecuteCommandEvent) response handling.
// Parses PyRpc ModEventS2C responses for ExecuteCommandOutputEvent /
// AfterExecuteCommandEvent and queues them by the request uuid.

#include <string>
#include <vector>
#include <mutex>
#include <condition_variable>
#include <chrono>
#include <unordered_map>
#include <queue>
#include <cstdint>
#include <cstdlib>   // strtoll（OnPlayerDie 的 pid 兼容字符串编码）

//  Minimal msgpack reader (enough for ModEventS2C payloads)
class MsgPackReader {
public:
    // 递归深度上限：skip() 是递归下降解析，网络数据不可信（PyRpc 200 包由服务端
    // 下发），恶意 0x91/0x81 嵌套链每字节加深一层 —— 无上限时约 2 万字节即可
    // 打爆接收线程 1MB 栈。与 NbtIo(maxDepth=64) / py_json_bridge(64) 同口径。
    static constexpr uint32_t kMaxMsgpackDepth = 64;

    const uint8_t* data;
    size_t len;
    size_t pos;

    MsgPackReader(const uint8_t* d, size_t l) : data(d), len(l), pos(0) {}

    bool eof() const { return pos >= len; }

    uint8_t peek() { return pos < len ? data[pos] : 0; }

    uint8_t read_u8() {
        if (pos >= len) return 0;
        return data[pos++];
    }

    uint32_t read_u32_be() {
        if (pos + 4 > len) { pos = len; return 0; }
        uint32_t v = ((uint32_t)data[pos] << 24) | ((uint32_t)data[pos+1] << 16) |
                     ((uint32_t)data[pos+2] << 8) | (uint32_t)data[pos+3];
        pos += 4;
        return v;
    }

    uint16_t read_u16_be() {
        if (pos + 2 > len) { pos = len; return 0; }
        uint16_t v = ((uint16_t)data[pos] << 8) | (uint16_t)data[pos+1];
        pos += 2;
        return v;
    }

    // Returns true and stores element count for array/map, false on error.
    bool read_array_len(uint32_t& out) {
        uint8_t b = read_u8();
        if ((b & 0xF0) == 0x90) { out = b & 0x0F; return true; }
        if (b == 0xDC) { out = read_u16_be(); return true; }
        if (b == 0xDD) { out = read_u32_be(); return true; }
        return false;
    }

    bool read_map_len(uint32_t& out) {
        uint8_t b = read_u8();
        if ((b & 0xF0) == 0x80) { out = b & 0x0F; return true; }
        if (b == 0xDE) { out = read_u16_be(); return true; }
        if (b == 0xDF) { out = read_u32_be(); return true; }
        return false;
    }

    // 该字节是否为一个「文本」前缀：str(fixstr/0xD9-0xDB) 或 bin(0xC4-0xC6)。
    // ⚠ 网易服务端下发 PyRpc/ModEventS2C 时，字符串是用 Go 的 []byte 打的 bin 类型
    //   （实测抓包：c4 0b "ModEventS2C"），而 neomega 解析侧开了 RawToString=true，
    //   把 bin 当字符串用。本工程早先只认 str 前缀，遇到 bin 直接解析失败 ——
    //   结果所有 AI 命令回执被静默丢弃（sendaicmd_with_resp 恒超时）。
    static bool is_text_prefix(uint8_t b) {
        return (b & 0xE0) == 0xA0 || b == 0xD9 || b == 0xDA || b == 0xDB ||
               b == 0xC4 || b == 0xC5 || b == 0xC6;
    }

    bool read_str(std::string& out) {
        uint8_t b = read_u8();
        uint32_t n = 0;
        if ((b & 0xE0) == 0xA0) { n = b & 0x1F; }
        else if (b == 0xD9) { n = read_u8(); }
        else if (b == 0xDA) { n = read_u16_be(); }
        else if (b == 0xDB) { n = read_u32_be(); }
        // bin 8/16/32：与 str 同样按字节序列读出（RawToString 语义）。
        else if (b == 0xC4) { n = read_u8(); }
        else if (b == 0xC5) { n = read_u16_be(); }
        else if (b == 0xC6) { n = read_u32_be(); }
        else return false;
        if (pos + n > len) { pos = len; return false; }
        out.assign((const char*)(data + pos), n);
        pos += n;
        return true;
    }

    // Skip one msgpack value of any type.
    // depth：递归深度上限。⚠ 网络数据不可信（PyRpc 200 包由服务端下发，AI 响应里的
    // 任意字段都能走到这里）：恶意构造的 0x91/0x81 嵌套链每字节加深一层递归，
    // 无上限时约 2 万字节即可打爆接收线程的 1MB 栈。上限取 64，与本工程其它
    // 解析器一致（NbtIo maxDepth=64 / py_json_bridge kJsonToPyMaxDepth=64 /
    // BlockActorData kMaxDepth=6）。
    bool skip(uint32_t depth = 0) {
        if (depth > kMaxMsgpackDepth) return false;
        if (pos >= len) return false;
        uint8_t b = data[pos];
        // positive fixint
        if (b < 0x80) { pos++; return true; }
        // fixmap
        if ((b & 0xF0) == 0x80) {
            uint32_t n = b & 0x0F; pos++;
            for (uint32_t i = 0; i < n; i++) { if (!skip(depth + 1)) return false; if (!skip(depth + 1)) return false; }
            return true;
        }
        // fixarray
        if ((b & 0xF0) == 0x90) {
            uint32_t n = b & 0x0F; pos++;
            for (uint32_t i = 0; i < n; i++) { if (!skip(depth + 1)) return false; }
            return true;
        }
        // fixstr
        if ((b & 0xE0) == 0xA0) {
            uint32_t n = b & 0x1F; pos++;
            pos += n; return pos <= len;
        }
        // nil
        if (b == 0xC0) { pos++; return true; }
        // false / true
        if (b == 0xC2 || b == 0xC3) { pos++; return true; }
        // bin 8/16/32
        if (b == 0xC4) { uint32_t n = read_u8(); pos += n; return pos <= len; }
        if (b == 0xC5) { uint32_t n = read_u16_be(); pos += n; return pos <= len; }
        if (b == 0xC6) { uint32_t n = read_u32_be(); pos += n; return pos <= len; }
        // float
        if (b == 0xCA) { pos += 5; return pos <= len; }
        if (b == 0xCB) { pos += 9; return pos <= len; }
        // int 8/16/32/64
        if (b == 0xD0) { pos += 2; return pos <= len; }
        if (b == 0xD1) { pos += 3; return pos <= len; }
        if (b == 0xD2) { pos += 5; return pos <= len; }
        if (b == 0xD3) { pos += 9; return pos <= len; }
        // uint 8/16/32/64
        if (b == 0xCC) { pos += 2; return pos <= len; }
        if (b == 0xCD) { pos += 3; return pos <= len; }
        if (b == 0xCE) { pos += 5; return pos <= len; }
        if (b == 0xCF) { pos += 9; return pos <= len; }
        // str 8/16/32
        if (b == 0xD9) { uint32_t n = read_u8(); pos += n; return pos <= len; }
        if (b == 0xDA) { uint32_t n = read_u16_be(); pos += n; return pos <= len; }
        if (b == 0xDB) { uint32_t n = read_u32_be(); pos += n; return pos <= len; }
        // array 16/32
        if (b == 0xDC) { uint32_t n = read_u16_be(); for (uint32_t i=0;i<n;i++) if(!skip(depth + 1)) return false; return true; }
        if (b == 0xDD) { uint32_t n = read_u32_be(); for (uint32_t i=0;i<n;i++) if(!skip(depth + 1)) return false; return true; }
        // map 16/32
        if (b == 0xDE) { uint32_t n = read_u16_be(); for (uint32_t i=0;i<n;i++) { if(!skip(depth + 1)) return false; if(!skip(depth + 1)) return false; } return true; }
        if (b == 0xDF) { uint32_t n = read_u32_be(); for (uint32_t i=0;i<n;i++) { if(!skip(depth + 1)) return false; if(!skip(depth + 1)) return false; } return true; }
        // negative fixint
        if (b >= 0xE0) { pos++; return true; }
        return false;
    }

    uint64_t read_u64_be() {
        if (pos + 8 > len) { pos = len; return 0; }
        uint64_t v = ((uint64_t)read_u32_be() << 32);
        v |= (uint64_t)read_u32_be();
        return v;
    }

    // 一个 map 字段的值与其 msgpack 类型。
    // ⚠ 必须保留类型：服务端下发的 is_last / executeResult 是 **bool**，
    // 旧实现只收字符串，bool 被当作「非字符串」跳过 —— is_last 恒 false、
    // AfterExecuteCommandEvent 的 executeResult 永远读不到，success 恒 false。
    struct MapField {
        enum Kind { OTHER = 0, STR, BOOL, INT };
        Kind kind;
        std::string s;
        bool b;
        int64_t i;
        MapField() : kind(OTHER), b(false), i(0) {}
    };

    // 读取一个标量（str / bool / int）；数组、浮点、二进制等其它类型只跳过。
    bool read_scalar(MapField& out) {
        out = MapField();
        if (pos >= len) return false;
        uint8_t b = data[pos];
        // str/bin 前缀判定（服务端用 bin 编码字符串，见 read_str 注释）
        if (is_text_prefix(b)) {
            if (!read_str(out.s)) return false;
            out.kind = MapField::STR;
            return true;
        }
        if (b == 0xC2 || b == 0xC3) { pos++; out.b = (b == 0xC3); out.kind = MapField::BOOL; return true; }
        if (b < 0x80) { pos++; out.i = (int64_t)b; out.kind = MapField::INT; return true; }
        if (b >= 0xE0) { pos++; out.i = (int64_t)(int8_t)b; out.kind = MapField::INT; return true; }
        if (b == 0xCC) { pos++; if (pos > len) return false; out.i = data[pos-1]; out.kind = MapField::INT; return true; }
        if (b == 0xCD) { pos++; if (pos + 2 > len) return false; out.i = read_u16_be(); out.kind = MapField::INT; return true; }
        if (b == 0xCE) { pos++; if (pos + 4 > len) return false; out.i = (int64_t)read_u32_be(); out.kind = MapField::INT; return true; }
        if (b == 0xCF) { pos++; if (pos + 8 > len) return false; out.i = (int64_t)read_u64_be(); out.kind = MapField::INT; return true; }
        if (b == 0xD0) { pos++; if (pos + 1 > len) return false; out.i = (int64_t)(int8_t)data[pos-1]; out.kind = MapField::INT; return true; }
        if (b == 0xD1) { pos++; if (pos + 2 > len) return false; out.i = (int64_t)(int16_t)read_u16_be(); out.kind = MapField::INT; return true; }
        if (b == 0xD2) { pos++; if (pos + 4 > len) return false; out.i = (int64_t)(int32_t)read_u32_be(); out.kind = MapField::INT; return true; }
        if (b == 0xD3) { pos++; if (pos + 8 > len) return false; out.i = (int64_t)read_u64_be(); out.kind = MapField::INT; return true; }
        out.kind = MapField::OTHER;
        return skip();
    }

    // 带类型读取一个 map。字符串键之外的键跳过（协议上不会出现）。
    bool read_map_fields(std::unordered_map<std::string, MapField>& out) {
        uint32_t n;
        if (!read_map_len(n)) return false;
        for (uint32_t i = 0; i < n; i++) {
            std::string key;
            uint8_t kb = peek();
            bool key_is_str = is_text_prefix(kb);
            if (key_is_str) { if (!read_str(key)) return false; }
            else { if (!skip()) return false; }
            MapField val;
            if (!read_scalar(val)) return false;
            if (key_is_str) out[key] = val;
        }
        return true;
    }
};

// 字段真值：bool 直取；兼容服务端某些版本把 bool 序列化成字符串/整数。
inline bool td_map_field_truthy(const MsgPackReader::MapField& f) {
    if (f.kind == MsgPackReader::MapField::BOOL) return f.b;
    if (f.kind == MsgPackReader::MapField::INT)  return f.i != 0;
    if (f.kind == MsgPackReader::MapField::STR)  return f.s == "true" || f.s == "True" || f.s == "1";
    return false;
}

//  AI command response queue (uuid -> list of output messages)
struct AIRespEntry {
    std::string uuid;
    std::string msg;        // from ExecuteCommandOutputEvent
    bool is_last;           // from ExecuteCommandOutputEvent
    bool has_result;        // AfterExecuteCommandEvent received
    bool success;           // executeResult
};

class AICommandResponseQueue {
public:
    static AICommandResponseQueue& instance() {
        static AICommandResponseQueue q;
        return q;
    }

    void push(const AIRespEntry& e) {
        // 加锁后入队并通知所有等待者。
        // 唤醒所有而非单个：因为多个 uuid 的等待者可能共享同一 cv，
        // 各自的 wait_until 会在谓词检查失败后自动重回等待。
        std::lock_guard<std::mutex> lk(mtx_);
        queues_[e.uuid].push(e);
        cv_.notify_all();
    }

    // 带 deadline 的阻塞 pop。返回：1 = 取到条目，0 = 超时未到，
    // -1 = 到条目但解析/队列错误。
    // 唤醒由 push() 的 notify_all 触发，无须 sleep_for 轮询；等待期间已释放 GIL。
    int wait_pop_until(const std::string& uuid, AIRespEntry& out,
                       std::chrono::steady_clock::time_point deadline) {
        std::unique_lock<std::mutex> lk(mtx_);
        cv_.wait_until(lk, deadline, [&] {
            auto it = queues_.find(uuid);
            return it != queues_.end() && !it->second.empty();
        });
        // wait_until 返回时：要么谓词为真（有数据），要么超时
        auto it = queues_.find(uuid);
        if (it == queues_.end() || it->second.empty()) return 0;
        out = it->second.front();
        it->second.pop();
        return 1;
    }

    void clear(const std::string& uuid) {
        std::lock_guard<std::mutex> lk(mtx_);
        queues_.erase(uuid);
    }

private:
    std::mutex mtx_;
    std::condition_variable cv_;
    std::unordered_map<std::string, std::queue<AIRespEntry>> queues_;
};

//  服务端的事件名压缩协议（实测抓包，短名版本）：
//    [ "r", [ <id>, "Minecraft:aiCommand:AfterExecuteCommandEvent" ], nil ]
//        → 注册：把整数 id 绑定到事件全名（只发一次，先于 c）
//    [ "c", [ <id>, { ...事件字段... } ], nil ]
//        → 调用：用 id 引用此前注册的事件名，第二个元素是事件字段 map
//  长名版本（旧协议/其它服务端）：
//    [ "ModEventS2C", [ pkg, mod, event, { ... } ], nil ]
//  两种都要认：只认长名版本时，短名服务端的回执会被整条丢弃。
namespace td_ai_event_registry {

inline std::mutex& reg_mutex() {
    static std::mutex m;
    return m;
}
inline std::unordered_map<int64_t, std::string>& reg_map() {
    static std::unordered_map<int64_t, std::string> m;
    return m;
}

// 记录一条 id -> 事件全名 的注册。
inline void register_name(int64_t id, const std::string& full_name) {
    std::lock_guard<std::mutex> lk(reg_mutex());
    reg_map()[id] = full_name;
}

// 查 id 对应的事件全名；未注册返回空串。
inline std::string lookup_name(int64_t id) {
    std::lock_guard<std::mutex> lk(reg_mutex());
    auto it = reg_map().find(id);
    if (it == reg_map().end()) return std::string();
    return it->second;
}

} // namespace td_ai_event_registry

// 把「短名事件」的完整名（如 "Minecraft:aiCommand:AfterExecuteCommandEvent"）
// 归一成裸事件名（"AfterExecuteCommandEvent"）；同时校验模块是 aiCommand。
// 返回 true 表示属于 AI 命令模块。
inline bool td_split_ai_event_name(const std::string& full, std::string& event_out) {
    // 期望形如 pkg:mod:event
    const size_t last = full.rfind(':');
    if (last == std::string::npos) return false;
    const size_t prev = full.rfind(':', last == 0 ? 0 : last - 1);
    if (prev == std::string::npos) return false;
    const std::string mod = full.substr(prev + 1, last - prev - 1);
    if (mod != "aiCommand") return false;
    event_out = full.substr(last + 1);
    return true;
}

// Try to parse a PyRpc rpcdata (msgpack) as an AI command response.
// If it is an ExecuteCommandOutputEvent or AfterExecuteCommandEvent,
// push the entry to the queue and return true.
inline bool try_parse_ai_response(const uint8_t* data, size_t len) {
    MsgPackReader r(data, len);
    uint32_t outer;
    if (!r.read_array_len(outer)) return false;
    if (outer < 2) return false;
    // element 0: type string "ModEventS2C"（长名版本）
    std::string type;
    if (!r.read_str(type)) return false;
    if (type != "ModEventS2C") {
        // 短名版本："r" = 注册 id -> 事件全名；"c" = 用 id 调用事件。
        if (type != "r" && type != "c") return false;
        uint32_t n;
        if (!r.read_array_len(n) || n < 2) return false;
        // element 0: 事件 id（msgpack 整数）
        MsgPackReader::MapField idf;
        if (!r.read_scalar(idf)) return false;
        if (idf.kind != MsgPackReader::MapField::INT) return false;
        if (type == "r") {
            // [ id, "pkg:mod:event" ]
            std::string full;
            if (!r.read_str(full)) return false;
            td_ai_event_registry::register_name(idf.i, full);
            return false;   // 注册包本身不产生回执
        }
        // type == "c"：第二个元素是事件字段 map。
        // 先查 id 对应的事件名；不是 aiCommand 模块的直接跳过。
        const std::string full = td_ai_event_registry::lookup_name(idf.i);
        std::string event;
        if (full.empty() || !td_split_ai_event_name(full, event)) return false;
        std::unordered_map<std::string, MsgPackReader::MapField> m;
        if (!r.read_map_fields(m)) return false;
        AIRespEntry e;
        e.has_result = false;
        e.success = false;
        e.is_last = false;
        if (event == "AfterExecuteCommandEvent") {
            auto it = m.find("uuid");
            if (it == m.end() || it->second.kind != MsgPackReader::MapField::STR) return false;
            e.uuid = it->second.s;
            auto rit = m.find("executeResult");
            e.has_result = true;
            e.success = (rit != m.end() && td_map_field_truthy(rit->second));
            AICommandResponseQueue::instance().push(e);
            return true;
        }
        if (event == "ExecuteCommandOutputEvent") {
            auto it = m.find("uuid");
            if (it == m.end() || it->second.kind != MsgPackReader::MapField::STR) return false;
            e.uuid = it->second.s;
            auto mit = m.find("msg");
            if (mit != m.end() && mit->second.kind == MsgPackReader::MapField::STR) e.msg = mit->second.s;
            auto lit = m.find("is_last");
            if (lit != m.end()) e.is_last = td_map_field_truthy(lit->second);
            AICommandResponseQueue::instance().push(e);
            return true;
        }
        return false;
    }
    // element 1: array of 4 [pkg, mod, event, data]
    uint32_t inner;
    if (!r.read_array_len(inner)) return false;
    if (inner < 4) return false;
    std::string pkg, mod, event;
    if (!r.read_str(pkg)) return false;
    if (!r.read_str(mod)) return false;
    if (!r.read_str(event)) return false;

    AIRespEntry e;
    e.has_result = false;
    e.success = false;
    e.is_last = false;

    if (event == "ExecuteCommandOutputEvent") {
        std::unordered_map<std::string, MsgPackReader::MapField> m;
        if (!r.read_map_fields(m)) return false;
        auto it = m.find("uuid");
        if (it == m.end() || it->second.kind != MsgPackReader::MapField::STR) return false;
        e.uuid = it->second.s;
        auto mit = m.find("msg");
        if (mit != m.end() && mit->second.kind == MsgPackReader::MapField::STR) e.msg = mit->second.s;
        auto lit = m.find("is_last");
        if (lit != m.end()) e.is_last = td_map_field_truthy(lit->second);
        AICommandResponseQueue::instance().push(e);
        return true;
    } else if (event == "AfterExecuteCommandEvent") {
        std::unordered_map<std::string, MsgPackReader::MapField> m;
        if (!r.read_map_fields(m)) return false;
        auto it = m.find("uuid");
        if (it == m.end() || it->second.kind != MsgPackReader::MapField::STR) return false;
        e.uuid = it->second.s;
        auto rit = m.find("executeResult");
        e.has_result = true;
        e.success = (rit != m.end() && td_map_field_truthy(rit->second));
        AICommandResponseQueue::instance().push(e);
        return true;
    }
    return false;
}

// 玩家死亡 / 重生（原 前置_玩家死亡检测 的解析部分，下沉到 C++）：
//   [ "ModEventS2C", [pkg, mod, "OnPlayerDie", { "die": bool, "pid": int }] ]
struct PlayerDieEvent {
    bool    valid = false;
    bool    died  = false;
    int64_t pid   = 0;      // 玩家实体唯一 ID（对应 players.getPlayerByUniqueID）
};

inline bool try_parse_player_die(const uint8_t* data, size_t len, PlayerDieEvent& out) {
    out = PlayerDieEvent();
    MsgPackReader r(data, len);
    uint32_t outer;
    if (!r.read_array_len(outer) || outer < 2) return false;
    std::string type;
    if (!r.read_str(type) || type != "ModEventS2C") return false;
    uint32_t inner;
    if (!r.read_array_len(inner) || inner < 4) return false;
    std::string pkg, mod, event;
    if (!r.read_str(pkg) || !r.read_str(mod) || !r.read_str(event)) return false;
    if (event != "OnPlayerDie") return false;

    std::unordered_map<std::string, MsgPackReader::MapField> m;
    if (!r.read_map_fields(m)) return false;
    auto pit = m.find("pid");
    if (pit == m.end()) return false;
    if (pit->second.kind == MsgPackReader::MapField::INT) {
        out.pid = pit->second.i;
    } else if (pit->second.kind == MsgPackReader::MapField::STR) {
        // 个别服务端把 pid 序列化成字符串；空串/非法值按解析失败处理。
        char* end = nullptr;
        const long long v = std::strtoll(pit->second.s.c_str(), &end, 10);
        if (!end || end == pit->second.s.c_str()) return false;
        out.pid = (int64_t)v;
    } else {
        return false;
    }
    auto dit = m.find("die");
    out.died  = (dit != m.end()) && td_map_field_truthy(dit->second);
    out.valid = true;
    return true;
}
