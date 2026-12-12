//  py_tooldelta_game_utils.cpp —— ToolDelta game_utils.py 对齐层
//  函数名/参数顺序来自 ToolDelta。命令往返由 prism 唯一实现（声明见 py_prism.h）；纯转发
//  wrapper 不写函数体，方法表直接指向 prism_* 实现。
//  超时单位：ToolDelta 用秒，prism/neolib 用毫秒，统一经 td_sec_to_ms 换算。
#define _HAS_STD_BYTE 0
#include <Python.h>
#include <string>
#include <cstddef>
#include <cmath>
#include <vector>
#include <stdint.h>

#include "py_tooldelta_shared.h"   // td_gen_uuid_36
#include "py_json_bridge.h"        // JsonStrToPy
#include "py_prism.h"              // prism_* 跨 TU 复用
#include "NeoLib.h"
#include "ClientInstance.h"        // g_connection_snapshot（ItemFrameDropItem 投递）
#include "BinaryWriter.h"          // varint 编码（网络 BlockPos）
#include <json/json.h>

extern "C" void FreeMem(void* p);

// 秒 → 毫秒，钳位 [1, 600000]（10 分钟）。
// `!(sec > 0.0)` 同时过滤 NaN；钳上限避免插件误传 1e9 长期占用调用线程。
static long long td_sec_to_ms(double sec) {
    if (!(sec > 0.0)) return 1;
    double ms = sec * 1000.0;
    if (ms > 600000.0) ms = 600000.0;
    long long r = (long long)ms;
    return r < 1 ? 1 : r;
}

// 调用 prism_* 实现。args 的所有权在本函数内释放；返回新引用（可能 NULL）。
static PyObject* td_call_prism(PyObject* (*fn)(PyObject*, PyObject*), PyObject* a) {
    if (!a) return NULL;
    PyObject* r = fn(NULL, a);
    Py_DECREF(a);
    return r;
}

// 从 dict 取 double，缺失或类型不符返回 def（不设 Python 异常）。
static double td_dict_get_double(PyObject* d, const char* k, double def) {
    PyObject* v = PyDict_GetItemString(d, k);   // borrowed
    if (!v) return def;
    if (PyFloat_Check(v)) return PyFloat_AsDouble(v);
    if (PyLong_Check(v)) {
        const long long iv = PyLong_AsLongLong(v);
        // 超界整数会让 PyLong_AsLongLong 留下 OverflowError：不清掉就是「结果在手、异常挂着」，
        // CPython 随后报 SystemError。这里按「值不可用」处理，绝不留 pending 异常。
        if (PyErr_Occurred()) { PyErr_Clear(); return def; }
        return static_cast<double>(iv);
    }
    return def;
}

// dict[key] = double（PyDict_SetItemString 不窃取，此处自行 DECREF）。
static bool td_dict_set_double(PyObject* dict, const char* key, double val) {
    PyObject* v = PyFloat_FromDouble(val);
    if (!v) return false;
    int rc = PyDict_SetItemString(dict, key, v);
    Py_DECREF(v);
    return rc == 0;
}

// 执行一条「需要响应」的命令，返回响应 JSON 转成的 Python 对象（通常 dict）；
// 超时/无响应返回 None。失败返回 NULL（异常已设）。
// websocket=True 用 origin=AutomationPlayer（ToolDelta sendwscmd），否则 origin=Player（sendcmd）。
static PyObject* td_cmd_with_resp_json(const char* cmd, double timeout_sec, bool websocket) {
    PyObject* r = td_call_prism(websocket ? prism_sendwscmd_with_resp : prism_sendcmd_with_resp,
                                Py_BuildValue("(sL)", cmd, td_sec_to_ms(timeout_sec)));
    if (!r) return NULL;
    if (r == Py_None || !PyUnicode_Check(r)) { Py_DECREF(r); Py_RETURN_NONE; }
    const char* s = PyUnicode_AsUTF8(r);    // UTF-8，与 Logger/控制台一致
    // AsUTF8 失败返回 NULL 且**已置异常**（如 MemoryError / 编码错误）。原实现把 NULL
    // 直接喂给 JsonStrToPy（其 NULL 分支返回 None）后带着未决异常返回 None，
    // CPython 在 C 函数返回处报 SystemError，污染下一次 Python 调用。
    if (!s) { Py_DECREF(r); return NULL; }
    PyObject* out = JsonStrToPy(s);         // 解析失败 → None，与「无响应」同路返回
    Py_DECREF(r);
    // 宿主把整个 CommandOutput 包在 {"SuccessCount":N,"messages":{...}} 里；
    // ToolDelta 的 Packet_CommandOutput.load 期望 CommandOrigin / OutputMessages 直接在根上，
    // 这里剥掉外层，插件拿到的就是上游形状。
    if (out && PyDict_Check(out)) {
        PyObject* inner = PyDict_GetItemString(out, "messages");   // borrowed
        if (inner && PyDict_Check(inner)) {
            Py_INCREF(inner);
            Py_DECREF(out);
            return inner;
        }
    }
    return out;                             // NULL = 内存不足，异常已设
}

// prisms 的扁平 {x,y,z,dimension,yaw} → ToolDelta getPos 的 {dimension, position:{x,y,z}, yRot}
// yaw 来自调用方（prism_get_player_pos 已解析朝向），这里只做形状映射；
// 旧实现对 yRot 硬编码 0.0，导致 getPos 永远拿不到朝向。
static PyObject* td_reshape_pos(PyObject* flat) {
    if (!flat) return NULL;
    if (!PyDict_Check(flat)) { Py_DECREF(flat); Py_RETURN_NONE; }
    const double x = td_dict_get_double(flat, "x", 0.0);
    const double y = td_dict_get_double(flat, "y", 0.0);
    const double z = td_dict_get_double(flat, "z", 0.0);
    const double yaw = td_dict_get_double(flat, "yaw", 0.0);
    long dim = 0;
    {
        PyObject* vd = PyDict_GetItemString(flat, "dimension");   // borrowed
        if (vd && PyLong_Check(vd)) {
            dim = (long)PyLong_AsLong(vd);
            if (PyErr_Occurred()) { PyErr_Clear(); dim = 0; }     // 同上：溢出不留 pending 异常
        }
    }
    Py_DECREF(flat);

    PyObject* position = PyDict_New();
    PyObject* d = PyDict_New();
    if (!position || !d) { Py_XDECREF(position); Py_XDECREF(d); return NULL; }
    if (!td_dict_set_double(position, "x", x) || !td_dict_set_double(position, "y", y) ||
        !td_dict_set_double(position, "z", z)) {
        Py_DECREF(position); Py_DECREF(d); return NULL;
    }
    int rc = PyDict_SetItemString(d, "position", position);
    Py_DECREF(position);
    if (rc != 0) { Py_DECREF(d); return NULL; }
    if (!td_dict_set_double(d, "yRot", yaw)) { Py_DECREF(d); return NULL; }
    {
        PyObject* vd = PyLong_FromLong(dim);
        if (!vd) { Py_DECREF(d); return NULL; }
        int rc2 = PyDict_SetItemString(d, "dimension", vd);
        Py_DECREF(vd);
        if (rc2 != 0) { Py_DECREF(d); return NULL; }
    }
    return d;
}

// ---- 发送类 ----

// sendcmd(cmd, waitForResp=False, timeout=30) -> dict|None
// ToolDelta sendcmd：机器人玩家身份（CommandOriginPlayer）
static PyObject* td_sendcmd(PyObject* self, PyObject* args) {
    (void)self;
    const char* cmd;
    int wait_for_resp = 0;
    double timeout_sec = 30.0;
    if (!PyArg_ParseTuple(args, "s|pd", &cmd, &wait_for_resp, &timeout_sec)) return NULL;
    if (!wait_for_resp) {
        // 不等响应：仍走 CommandRequest（rid 仅用于协议配对），释放 GIL。
        std::string rid = td_gen_uuid_36();
        Py_BEGIN_ALLOW_THREADS
        SendPlayerCommandNeedResponse((char*)cmd, (char*)rid.c_str());
        Py_END_ALLOW_THREADS
        Py_RETURN_NONE;
    }
    return td_cmd_with_resp_json(cmd, timeout_sec, false);
}

// sendwscmd(cmd, waitForResp=False, timeout=30) -> dict|None
// ToolDelta sendwscmd：WebSocket 身份（CommandOriginAutomationPlayer）。
// 旧实现与 sendcmd 共用同一函数，origin 恒为 Player —— 租赁服按 WebSocket 身份
// 授权时命令会被静默拒绝。
static PyObject* td_sendwscmd(PyObject* self, PyObject* args) {
    (void)self;
    const char* cmd;
    int wait_for_resp = 0;
    double timeout_sec = 30.0;
    if (!PyArg_ParseTuple(args, "s|pd", &cmd, &wait_for_resp, &timeout_sec)) return NULL;
    if (!wait_for_resp) {
        std::string rid = td_gen_uuid_36();
        Py_BEGIN_ALLOW_THREADS
        SendWebSocketCommandNeedResponse((char*)cmd, (char*)rid.c_str());
        Py_END_ALLOW_THREADS
        Py_RETURN_NONE;
    }
    return td_cmd_with_resp_json(cmd, timeout_sec, true);
}

// tellrawText(player, title=None, text="") -> None，有 title 时拼成 "<title§r> text"
static PyObject* td_tellraw_text(PyObject* self, PyObject* args) {
    (void)self;
    const char* player;
    const char* title = NULL;
    const char* text = "";
    if (!PyArg_ParseTuple(args, "s|zz", &player, &title, &text)) return NULL;
    std::string body;
    if (title && *title) {
        // "\xC2\xA7" = UTF-8 的 §（MC 格式化转义符），用转义避免源码编码歧义
        body = std::string("<") + title + "\xC2\xA7r> " + (text ? text : "");
    } else {
        body = text ? text : "";
    }
    return td_call_prism(prism_send_targeted, Py_BuildValue("(ss)", player, body.c_str()));
}

// ---- 查询类 ----

// bot_name() -> str|None，来源 GetClientMaintainedBotBasicInfo() 的 JSON。
// 字段名是 neomega 的 BotName（见 ToolDelta neo_conn.py ClientMaintainedBotBasicInfo）；
// 旧实现读 "name"，该键在基础信息里不存在，导致永远返回 None。
// 非 static：engine 模块也把它暴露成 get_robotname / bot_name
//（声明在 py_tooldelta_shared.h，实现在本 TU，两个模块共用同一份解析）。
PyObject* td_bot_name_impl(PyObject* self, PyObject* args) {
    (void)self; (void)args;
    // 快路径：NeoLib 的本地名字快照，不再每次拼完整基础信息 JSON。
    if (char* name = NeoGetLocalPlayerName()) {
        PyObject* r = PyUnicode_FromString(name);
        FreeMem(name);
        return r;
    }
    // 兜底：某些部署会把 BotName 写进缓存的 neomega 基础信息。
    char* info = GetClientMaintainedBotBasicInfo();
    if (!info) Py_RETURN_NONE;
    std::string name;
    Json::Reader r; Json::Value root;
    if (r.parse(info, root)) {
        if (root.isMember("BotName") && root["BotName"].isString())
            name = root["BotName"].asString();
        else if (root.isMember("name") && root["name"].isString())
            name = root["name"].asString();
    }
    FreeMem(info);
    if (name.empty()) Py_RETURN_NONE;
    return PyUnicode_FromString(name.c_str());
}

// get_pos_xyz(playername|None, timeout=30) -> (x,y,z)|None
// timeout 仅用于兼容 ToolDelta 调用形态；本地状态直读，无需等待。
static PyObject* td_get_pos_xyz(PyObject* self, PyObject* args) {
    (void)self;
    PyObject* name = Py_None;
    double timeout_sec = 30.0;
    if (!PyArg_ParseTuple(args, "|Od", &name, &timeout_sec)) return NULL;
    (void)timeout_sec;
    return td_call_prism(prism_get_pos_xyz, Py_BuildValue("(O)", name));
}

// getPos(target, timeout=5) -> dict{position,dimension,yRot}|None
static PyObject* td_get_pos(PyObject* self, PyObject* args) {
    (void)self;
    const char* target;
    double timeout_sec = 5.0;
    if (!PyArg_ParseTuple(args, "s|d", &target, &timeout_sec)) return NULL;
    (void)timeout_sec;
    PyObject* flat = td_call_prism(prism_get_player_pos, Py_BuildValue("(s)", target));
    return td_reshape_pos(flat);
}

// waitMsg(playername|timeout, timeout=30) -> str|None
// 两种调用形态：waitMsg("Steve", 30)（ToolDelta 按玩家过滤）与 waitMsg(10)（等任意玩家）。
static PyObject* td_wait_msg(PyObject* self, PyObject* args) {
    (void)self;
    PyObject* player = Py_None;
    double timeout_sec = 30.0;
    const Py_ssize_t n = PyTuple_Size(args);
    if (n < 0) return NULL;
    if (n >= 1) {
        PyObject* a0 = PyTuple_GetItem(args, 0);   // borrowed
        if (!a0) return NULL;
        if (PyUnicode_Check(a0) || a0 == Py_None) {
            player = a0;
            if (n >= 2) {
                PyObject* a1 = PyTuple_GetItem(args, 1);
                if (!a1) return NULL;
                timeout_sec = PyFloat_AsDouble(a1);
                if (PyErr_Occurred()) return NULL;
            }
        } else if (PyLong_Check(a0) || PyFloat_Check(a0)) {
            timeout_sec = PyFloat_AsDouble(a0);
            if (PyErr_Occurred()) return NULL;
        } else {
            PyErr_SetString(PyExc_TypeError, "waitMsg(playername|timeout, timeout=30)");
            return NULL;
        }
    }
    // "O" 会 INCREF；player 为 None 时 prism 侧按「任意玩家」处理
    return td_call_prism(prism_wait_msg, Py_BuildValue("(OL)", player, td_sec_to_ms(timeout_sec)));
}

// chat_offer(playername, msg) -> bool
// 兼容层 on_text 派发 ListenChat 之前调用：该聊天已被某个 waitMsg 取走时返回 True，
// 调用方据此跳过插件聊天回调（ToolDelta ConsumeChat 语义）。
static PyObject* td_chat_offer(PyObject* self, PyObject* args) {
    (void)self;
    const char* player = NULL;
    const char* msg = NULL;
    if (!PyArg_ParseTuple(args, "ss", &player, &msg)) return NULL;
    return td_call_prism(prism_chat_offer, Py_BuildValue("(ss)", player, msg));
}

// getScore(scb_name, target, timeout=30) -> int|None
static PyObject* td_get_score(PyObject* self, PyObject* args) {
    (void)self;
    const char* scb; const char* target;
    double timeout_sec = 30.0;
    if (!PyArg_ParseTuple(args, "ss|d", &scb, &target, &timeout_sec)) return NULL;
    return td_call_prism(prism_get_score,
                         Py_BuildValue("(ssL)", scb, target, td_sec_to_ms(timeout_sec)));
}

// getMultiScore(scb_name, target, timeout=30) -> int|dict
// prism 返回 {player: {board: score}}。严格对齐上游 ToolDelta 语义：
//   scb == "*" 且多目标（* 或 @选择器） -> {对象: {板: 分}}
//   scb == "*" 且单目标                -> {板: 分}
//   具体板 + 多目标                    -> {对象: 分}
//   具体板 + 单目标                    -> int（单个分数）
static PyObject* td_get_multi_score(PyObject* self, PyObject* args) {
    (void)self;
    const char* scb; const char* target;
    double timeout_sec = 30.0;
    if (!PyArg_ParseTuple(args, "ss|d", &scb, &target, &timeout_sec)) return NULL;
    PyObject* all = td_call_prism(prism_get_multi_score,
                                  Py_BuildValue("(sL)", target, td_sec_to_ms(timeout_sec)));
    if (!all) return NULL;
    if (!PyDict_Check(all)) return all;   // 异常形态原样透出

    const std::string scb_s(scb);
    const std::string target_s(target);
    const bool multiple_targets = (target_s == "*") || (!target_s.empty() && target_s[0] == '@');

    // 单目标：prism 的 {对象: {板: 分}} 只含一个对象，取它作为唯一来源
    PyObject* single_inner = NULL;   // borrowed
    if (!multiple_targets) {
        PyObject *k = NULL, *v = NULL;
        Py_ssize_t pos = 0;
        while (PyDict_Next(all, &pos, &k, &v)) {
            if (PyDict_Check(v) && PyDict_Size(v) > 0) { single_inner = v; break; }
        }
    }

    // scb == "*"
    if (scb_s == "*") {
        if (multiple_targets) {
            if (PyDict_Size(all) == 0) {
                Py_DECREF(all);
                PyErr_SetString(PyExc_RuntimeError, "获取计分板分数失败");
                return NULL;
            }
            return all;   // {对象: {板: 分}}
        }
        if (!single_inner) {
            Py_DECREF(all);
            PyErr_SetString(PyExc_RuntimeError, "获取计分板分数失败");
            return NULL;
        }
        Py_INCREF(single_inner);   // 单目标 -> {板: 分}
        Py_DECREF(all);
        return single_inner;
    }

    // 具体板名 + 单目标 -> int
    if (!multiple_targets) {
        PyObject* score = single_inner ? PyDict_GetItemString(single_inner, scb) : NULL; // borrowed
        if (!score) {
            Py_DECREF(all);
            PyErr_SetString(PyExc_RuntimeError, "获取计分板分数失败");
            return NULL;
        }
        Py_INCREF(score);
        Py_DECREF(all);
        return score;
    }

    // 具体板名 + 多目标 -> {对象: 分}
    PyObject* out = PyDict_New();
    if (!out) { Py_DECREF(all); return NULL; }
    PyObject *k = NULL, *v = NULL;
    Py_ssize_t pos = 0;
    while (PyDict_Next(all, &pos, &k, &v)) {
        if (!PyDict_Check(v)) continue;
        PyObject* score = PyDict_GetItemString(v, scb);   // borrowed
        if (!score) continue;
        if (PyDict_SetItem(out, k, score) != 0) { Py_DECREF(out); Py_DECREF(all); return NULL; }
    }
    Py_DECREF(all);
    // 上游 getMultiScore 在「没有取到任何分数项」时抛 Exception；旧实现返回 {}
    // 会让调用方把「查询失败」误当成「0 个分数项」。
    if (PyDict_Size(out) == 0) {
        Py_DECREF(out);
        PyErr_SetString(PyExc_RuntimeError, "获取计分板分数失败");
        return NULL;
    }
    return out;
}

// getTarget(selector, timeout=5) -> list[str]，selector 必须 @ 开头
static PyObject* td_get_target(PyObject* self, PyObject* args) {
    (void)self;
    const char* selector;
    double timeout_sec = 5.0;
    if (!PyArg_ParseTuple(args, "s|d", &selector, &timeout_sec)) return NULL;
    if (selector[0] != '@') {
        PyErr_SetString(PyExc_ValueError,
                        "getTarget 必须使用目标选择器（以 @ 开头，如 @a / @e[type=player]）");
        return NULL;
    }
    return td_call_prism(prism_get_target,
                         Py_BuildValue("(sL)", selector, td_sec_to_ms(timeout_sec)));
}

// isCmdSuccess(cmd, timeout=30) -> bool
static PyObject* td_is_cmd_success(PyObject* self, PyObject* args) {
    (void)self;
    const char* cmd;
    double timeout_sec = 30.0;
    if (!PyArg_ParseTuple(args, "s|d", &cmd, &timeout_sec)) return NULL;
    return td_call_prism(prism_is_cmd_success,
                         Py_BuildValue("(sL)", cmd, td_sec_to_ms(timeout_sec)));
}

// getItem(target, itemName, itemSpecialID=-1, timeout=5) -> int
// specialID = -1 是 MC 约定的「任意特殊值」，与 ToolDelta 默认值一致。
static PyObject* td_get_item(PyObject* self, PyObject* args) {
    (void)self;
    const char* target; const char* item;
    int special = -1;
    double timeout_sec = 5.0;
    if (!PyArg_ParseTuple(args, "ss|id", &target, &item, &special, &timeout_sec)) return NULL;
    return td_call_prism(prism_get_item,
                         Py_BuildValue("(ssiL)", target, item, special, td_sec_to_ms(timeout_sec)));
}

// queryPlayerInventory(selector, timeout=5) -> dict|None
// prism 返回原始 JSON 字符串，这里解析成 Python 对象。
static PyObject* td_query_player_inventory(PyObject* self, PyObject* args) {
    (void)self;
    const char* selector;
    double timeout_sec = 5.0;
    if (!PyArg_ParseTuple(args, "s|d", &selector, &timeout_sec)) return NULL;
    PyObject* raw = td_call_prism(prism_query_player_inventory,
                                  Py_BuildValue("(sL)", selector, td_sec_to_ms(timeout_sec)));
    if (!raw) return NULL;
    if (raw == Py_None || !PyUnicode_Check(raw)) return raw;
    const char* s = PyUnicode_AsUTF8(raw);
    // 同上：NULL 表示已置异常，必须上抛而不是当「解析失败」吞掉。
    if (!s) { Py_DECREF(raw); return NULL; }
    PyObject* out = JsonStrToPy(s);   // 解析失败 → None
    Py_DECREF(raw);
    return out;
}

// getTickingAreaList(timeout=5) -> dict
static PyObject* td_get_ticking_area_list(PyObject* self, PyObject* args) {
    (void)self;
    double timeout_sec = 5.0;
    if (!PyArg_ParseTuple(args, "|d", &timeout_sec)) return NULL;
    return td_call_prism(prism_get_ticking_area_list, Py_BuildValue("(L)", td_sec_to_ms(timeout_sec)));
}

// set_player_effect(player, effect, duration, level, particles=True) -> None
static PyObject* td_set_player_effect(PyObject* self, PyObject* args) {
    (void)self;
    const char* player; const char* effect;
    int duration; int level;
    PyObject* particles = NULL;
    if (!PyArg_ParseTuple(args, "ssii|O", &player, &effect, &duration, &level, &particles)) return NULL;
    if (!particles) particles = Py_True;   // 借用；Py_BuildValue("O") 会 INCREF
    return td_call_prism(prism_player_effect,
                         Py_BuildValue("(ssiiO)", player, effect, duration, level, particles));
}

// take_item_out_item_frame(pos) -> None
// 上游 ToolDelta game_utils.py:504：tp 到展示框坐标 -> 发 ItemFrameDropItem(71) -> tp 回原位。
// ItemFrameDropItem 负载 = 网络 BlockPos（x/z 有符号 varint，y 无符号 varint，
// 与 CommandBlockUpdate 的 WriteUBlockPos 同编码）。
// bot 名/坐标拿不到（未连接）时跳过 tp 外壳，仍然发掉落包 —— tp 只是「进交互距离」，
// 掉落包本身才是功能本体。
static PyObject* td_take_item_out_item_frame(PyObject* self, PyObject* args) {
    (void)self;
    PyObject* pos = NULL;
    if (!PyArg_ParseTuple(args, "O", &pos)) return NULL;
    if (!PySequence_Check(pos) || PySequence_Size(pos) < 3) {
        PyErr_SetString(PyExc_TypeError, "take_item_out_item_frame(pos): pos 必须是 (x, y, z) 序列");
        return NULL;
    }
    // PySequence_Fast：tuple/list 零拷贝借引用，避免 GetItem 新引用泄漏
    PyObject* seq = PySequence_Fast(pos, "pos 必须是序列");
    if (!seq) return NULL;
    double fx = PyFloat_AsDouble(PySequence_Fast_GET_ITEM(seq, 0));
    double fy = PyFloat_AsDouble(PySequence_Fast_GET_ITEM(seq, 1));
    double fz = PyFloat_AsDouble(PySequence_Fast_GET_ITEM(seq, 2));
    Py_DECREF(seq);
    if (PyErr_Occurred()) return NULL;
    // 方块坐标向下取整（负坐标用 floor，截断会指到相邻方块）
    const int bx = (int)std::floor(fx);
    const int by = (int)std::floor(fy);
    const int bz = (int)std::floor(fz);

    // bot 名（tp 需要）：基础信息里的键是 neomega 的 BotName
    std::string bot_name;
    char* info = GetClientMaintainedBotBasicInfo();
    if (info) {
        Json::Reader r; Json::Value root;
        if (r.parse(info, root)) {
            if (root.isMember("BotName") && root["BotName"].isString())
                bot_name = root["BotName"].asString();
            else if (root.isMember("name") && root["name"].isString())
                bot_name = root["name"].asString();
        }
        FreeMem(info);
    }
    // bot 当前位置（tp 回去用）
    double sx = 0, sy = 0, sz = 0;
    bool has_pos = false;
    char* posj = GetPlayerPos();
    if (posj) {
        Json::Reader r; Json::Value root;
        if (r.parse(posj, root)) {
            sx = root.get("x", 0.0).asDouble();
            sy = root.get("y", 0.0).asDouble();
            sz = root.get("z", 0.0).asDouble();
            has_pos = true;
        }
        FreeMem(posj);
    }

    const bool can_tp = !bot_name.empty() && has_pos;
    if (can_tp) {
        char cmd[128];
        snprintf(cmd, sizeof(cmd), "tp %s %d %d %d", bot_name.c_str(), bx, by, bz);
        PyObject* r = td_call_prism(prism_sendwocmd, Py_BuildValue("(s)", cmd));
        Py_XDECREF(r);
    }

    // ItemFrameDropItem(71)：{ pid, varint(x), uvarint(y), varint(z) }
    BinaryWriter bw;
    bw.WriteVarInt(bx);
    bw.WriteVarUInt((unsigned int)by);
    bw.WriteVarInt(bz);
    std::vector<uint8_t> pkt = bw.vect();
    pkt.insert(pkt.begin(), (uint8_t)71);
    if (std::shared_ptr<ConnectInstance> conn = g_connection_snapshot()) {
        Py_BEGIN_ALLOW_THREADS
        conn->WritePacket(pkt);
        Py_END_ALLOW_THREADS
    }

    if (can_tp) {
        char cmd[128];
        snprintf(cmd, sizeof(cmd), "tp %s %d %d %d", bot_name.c_str(), (int)sx, (int)sy, (int)sz);
        PyObject* r = td_call_prism(prism_sendwocmd, Py_BuildValue("(s)", cmd));
        Py_XDECREF(r);
    }
    Py_RETURN_NONE;
}

//  方法表
// 命名与参数顺序对齐 ToolDelta game_utils.py。
// 一个底层实现只保留一个上游标准名：snake_case 别名不再重复注册，
// 避免同一函数被多个入口注册导致「改名后旧入口仍生效」的静默分叉。
static PyMethodDef td_game_utils_methods[] = {
    // ---- 发送类 ----
    {"sendcmd",              td_sendcmd,                METH_VARARGS, "sendcmd(cmd, waitForResp=False, timeout=30) -> dict|None"},
    {"sendwscmd",            td_sendwscmd,              METH_VARARGS, "sendwscmd(cmd, waitForResp=False, timeout=30) -> dict|None（WebSocket 身份）"},
    {"sendwocmd",            prism_sendwocmd,           METH_VARARGS, "sendwocmd(cmd) -> None（SuppressOutput=True）"},
    {"rawText",              prism_send_targeted,       METH_VARARGS, "rawText(player, text) -> None（tellraw）"},
    {"tellrawText",          td_tellraw_text,           METH_VARARGS, "tellrawText(player, title=None, text='') -> None"},

    // ---- 查询类 ----
    {"allplayers",           prism_get_player_list,     METH_NOARGS,  "allplayers() -> list[str]"},
    {"get_robotname",        td_bot_name_impl,          METH_NOARGS,  "get_robotname() -> str|None（机器人名字）"},
    {"getPosXYZ",            td_get_pos_xyz,            METH_VARARGS, "getPosXYZ(playername, timeout=30) -> (x,y,z)|None"},
    {"getPos",               td_get_pos,                METH_VARARGS, "getPos(target, timeout=5) -> dict{position,dimension,yRot}|None"},
    {"waitMsg",              td_wait_msg,               METH_VARARGS, "waitMsg(playername|timeout, timeout=30) -> str|None"},
    {"chat_offer",           td_chat_offer,              METH_VARARGS, "chat_offer(playername, msg) -> bool（ConsumeChat 内部接口）"},
    {"getScore",             td_get_score,              METH_VARARGS, "getScore(scb_name, target, timeout=30) -> int|None"},
    {"getMultiScore",        td_get_multi_score,        METH_VARARGS, "getMultiScore(scb_name, target, timeout=30) -> dict"},
    {"getTarget",            td_get_target,             METH_VARARGS, "getTarget(selector, timeout=5) -> list[str]"},
    {"isCmdSuccess",         td_is_cmd_success,         METH_VARARGS, "isCmdSuccess(cmd, timeout=30) -> bool"},
    {"getItem",              td_get_item,               METH_VARARGS, "getItem(target, itemName, itemSpecialID=-1, timeout=5) -> int"},
    {"is_op",                prism_is_op,               METH_VARARGS, "is_op(playername) -> bool"},
    {"getBlockTile",         prism_get_block_name,      METH_VARARGS, "getBlockTile(x, y, z) -> str|None"},
    {"queryPlayerInventory", td_query_player_inventory, METH_VARARGS, "queryPlayerInventory(selector, timeout=5) -> dict|None"},
    {"getTickingAreaList",   td_get_ticking_area_list,  METH_VARARGS, "getTickingAreaList(timeout=5) -> dict"},
    {"set_player_effect",    td_set_player_effect,      METH_VARARGS, "set_player_effect(player, effect, duration, level, particles=True) -> None"},
    {"take_item_out_item_frame", td_take_item_out_item_frame, METH_VARARGS, "take_item_out_item_frame(pos) -> None（tp到展示框 -> 发ItemFrameDropItem(71) -> tp回）"},

    {NULL, NULL, 0, NULL}
};

// 由 py_tooldelta.cpp（模块聚合入口）调用
extern "C" PyMethodDef* get_td_game_utils_methods(void) { return td_game_utils_methods; }
