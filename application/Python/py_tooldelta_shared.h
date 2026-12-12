#pragma once
// Shared helpers for the tooldelta Python C extension modules.
// Keeps uuid / string / json helpers in one place so sub-modules do not duplicate them.

#include <Python.h>
#include <string>
#include <vector>

#include <json/json.h>

class ClientInstance;

// Global client instance (defined in application.cpp; null after disconnect)
extern ClientInstance* g_client_instance;

// Convert a C string to a Python str; return None if null.
PyObject* td_pystr_or_none(const char* s);

// Convert a malloc/FreeMem-owned C string to Python str and free it.
PyObject* td_take_pystr_and_free(char* s);

// Generate 16 random bytes (used as command UUID).
std::string td_gen_uuid_16();

// Generate a 36-char uuid string (8-4-4-4-12 hex).
std::string td_gen_uuid_36();

// Parse a JSON position string {"x":..,"y":..,"z":..} into a Python (x,y,z) tuple.
PyObject* td_parse_pos_json_to_tuple(const char* jsonStr);

// bot_name() -> str|None：从 GetClientMaintainedBotBasicInfo() 的 JSON 里取 "BotName"
// （neomega 字段名；兼容旧代码读 "name"）。
// 原先是 py_tooldelta_game_utils.cpp 里的 static，只有 tooldelta 模块的一个表项能用；
// engine 模块也要暴露同名接口（插件侧统一 `getattr(engine, 'get_robotname')`），
// 故把实现提成本 TU 可见的唯一一份，两个模块共用，避免第二份 JSON 解析副本漂移。
PyObject* td_bot_name_impl(PyObject* self, PyObject* args);

//  JSON 转义 / 玩家选择器
// 下面两组实现原先在 Python/py_prism_game.cpp 与 Python/py_tooldelta_frame.cpp
// 各有一份逐 token 等价的 static 副本（命名不同：prism_* / td_*）。同一个 JSON 转义
// 契约分成三份的代价很直接：少一个  /  就让 tellraw 的 JSON 解析失败，而这种
// 失败只在特定字符串上出现、极难复现。收敛到本头文件为 inline，各 TU 共用一份。

// JSON 字符串转义（不含外层引号）。与 Python json.dumps(ensure_ascii=False) 的
// 字符串转义结果一致；控制字符走 \u00XX。
inline std::string td_escape_json_str(const char* s) {
    std::string out;
    static const char* hx = "0123456789abcdef";
    for (const unsigned char* p = (const unsigned char*)s; *p; p++) {
        switch (*p) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                // 其余控制字符必须转义，否则 tellraw / titleraw 的 JSON 直接解析失败
                if (*p < 0x20) {
                    out += "\\u00";
                    out.push_back(hx[(*p >> 4) & 0xF]);
                    out.push_back(hx[*p & 0xF]);
                } else {
                    out.push_back((char)*p);
                }
        }
    }
    return out;
}

// 与 ToolDelta utils.to_player_selector 一致：非 @ 开头的名字转成 @a[name="X"]，
// 已是选择器（@ 开头）则原样返回。tellraw/title 直接拼裸名字在部分服务端会被解析器拒绝。
inline std::string td_player_selector(const char* target) {
    if (!target) return "@a";
    if (target[0] == '@') return std::string(target);
    return std::string("@a[name=\"") + target + "\"]";
}

//  命令响应载荷适配（CommandOutput 的两种形态）
// 响应载荷有两种形态：
//   ① {"SuccessCount":N,"messages":{...CommandOutput...}}  —— 宿主 NeoPushCommandOutput 格式
//   ② 扁平 CommandOutput（OutputMessages 直接在根上）
// 原先 Python/engine_query.cpp 的 engine_* 与 Python/py_prism_game.cpp 的 prism_*
// 各有一份逐 token 等价的副本（106 / 65 / 94 token），命名不同、逻辑完全相同。
// 其中一处的注释曾写「两个 TU 各留一份可避免跨模块头依赖」，但那个文件本来就
// include 了本头文件 —— 前提不成立，纯属复制粘贴。收敛到本头文件为 inline。

// 从响应根节点取 OutputMessages 数组（缺失返回 nullptr）。
inline const Json::Value* td_cmd_messages(const Json::Value& root) {
    if (root.isArray()) return &root;
    if (root.isMember("messages")) {
        const Json::Value& m = root["messages"];
        if (m.isArray()) return &m;
        if (m.isObject() && m.isMember("OutputMessages") && m["OutputMessages"].isArray())
            return &m["OutputMessages"];
    }
    if (root.isMember("OutputMessages") && root["OutputMessages"].isArray())
        return &root["OutputMessages"];
    return nullptr;
}

// 取一条输出项的 Parameters 数组（缺失返回 nullptr）。
inline const Json::Value* td_msg_params(const Json::Value& m) {
    if (!m.isObject()) return nullptr;
    if (m.isMember("Parameters") && m["Parameters"].isArray()) return &m["Parameters"];
    if (m.isMember("parameters") && m["parameters"].isArray()) return &m["parameters"];
    return nullptr;
}

// 取一条输出项的文本（大小写两套键都认）。
inline std::string td_msg_text(const Json::Value& m) {
    if (m.isString()) return m.asString();
    if (!m.isObject()) return std::string();
    if (m.isMember("Message") && m["Message"].isString()) return m["Message"].asString();
    if (m.isMember("message") && m["message"].isString()) return m["message"].asString();
    return std::string();
}

// 去掉命令行首的 '。本项目有两条上层入口（engine 与 prism/tooldelta），
// 它们各自实现了一份完全相同的去斜杠，收敛到这里。
inline std::string td_strip_leading_slash(const char* cmd) {
    std::string s = cmd ? cmd : "";
    if (!s.empty() && s[0] == '/') s.erase(0, 1);
    return s;
}

// ── 命令通道重定向（SettingsCommand 140 / CommandRequest 77 → aiCommand）──────
// 背景：140 包在联机服上只在本地执行，77 还受 512 字节命令包上限约束；而
// ModEvent aiCommand/ExecuteCommandEvent 由服务端按「玩家发指令」执行，是 LC_Build
// 在租赁服上真正能落方块的那条通道（等价 ToolDelta sendaicmdonly）。
// 这里把 Python 侧所有单条/批量命令入口统一改走它，失败时调用方回退原通道。
// 实现在 py_tooldelta_frame.cpp（与 sendaicmdonly 共用同一套 msgpack/PyRpc 拼装）。

// 通道是否可用：有活动连接且拿得到 bot runtime id（否则服务端关联不到玩家）。
bool td_ai_cmd_route_ready();

// 单条重定向。uuidOrNull 为空时内部生成；返回是否已按 aiCommand 投递。
bool td_ai_cmd_route(const std::string& cmd, const char* uuidOrNull);

// 批量重定向：一次性拼成多帧、按 256KB 分段 WriteFramedBatch。
// 返回实际投递条数（0 或连接不可用时调用方回退原通道）。
int td_ai_cmd_route_batch(const std::vector<std::string>& cmds);
