// 命令响应载荷适配（td_cmd_messages / td_msg_text / td_msg_params）实现已收敛到
// Python/py_tooldelta_shared.h 的 inline 版本，与 Python/engine_query.cpp 共用同一份。
// 原本两个 TU 各有一份逐 token 等价的 static 副本（106 / 65 / 94 token）。

//  py_prism_game.cpp —— prism 模块 game.* 对齐层（全部函数实现）
//  模块入口在 py_prism.cpp。与 engine / neolib 底层重复的函数不在此实现；
//  供 py_tooldelta_game_utils.cpp 复用的实现声明在 py_prism.h。
#define _HAS_STD_BYTE 0
#include <Python.h>
#include <string>
#include <vector>
#include <stdint.h>
#include <chrono>
#include <thread>
#include <algorithm>
#include <sstream>
#include <cstddef>
#include <map>
#include <set>
#include "py_tooldelta_shared.h"
#include "py_json_bridge.h"
#include "NeoLib.h"
#include "CommandRequest.h"
#include "SettingsCommand.h"
#include "ClientInstance.h"
#include "LocalPlayer.h"
#include "PlayerAction.h"
#include "PlayerAuthInput.h"
#include "MovePlayer.h"
#include "StartupParams.h"
#include "BlockRegistry.h"
#include "json/json.h"

extern "C" void FreeMem(void* p);

//  辅助：JSON 字符串转义

//  命令响应等待：条件变量
// 响应由本进程产生（onIDCommandOutput -> NeoPushCommandOutput），故用条件变量驱动：入队即
// 唤醒等待方，无响应期间零唤醒。每次调用最多阻塞一个切片，随后把控制权交回调用方去判 deadline。

// 等待切片（ms）。响应到达时立即被唤醒，故切片只影响「无响应时多久回头检查一次
// deadline」的粒度。
static constexpr int kRespWaitSliceMs = 50;

// 等待一次命令响应：返回非空即拿到（调用方负责 FreeMem）；返回空表示本切片内没有响应，
// 由调用方外层 while 继续判 deadline（本函数不判超时）。空响应不算「拿到」。
// 必须在 Py_BEGIN_ALLOW_THREADS 块内调用。
char* prism_wait_cmd_response(int& wait_slice_ms) {
    char* resp = ConsumeCommandResponseCB();
    if (resp) {
        if (*resp) return resp;
        FreeMem(resp);
    }
    int wait_ms = wait_slice_ms;
    if (wait_ms < kRespWaitSliceMs) wait_ms = kRespWaitSliceMs;
    NeoWaitCommandResponse(wait_ms);
    wait_slice_ms = kRespWaitSliceMs;   // 后续切片固定即可，无须再逐级放大
    resp = ConsumeCommandResponseCB();
    if (resp) {
        if (*resp) return resp;
        FreeMem(resp);
    }
    return nullptr;
}

// sendwocmd(cmd) — 通过 SettingsCommand 通道发送命令（SuppressOutput=true）
// 与 engine.settingscommand 有差异：engine 默认 SuppressOutput=false
PyObject* prism_sendwocmd(PyObject* self, PyObject* args) {
    const char* cmd;
    if (!PyArg_ParseTuple(args, "s", &cmd)) return NULL;
    SettingsCommand sc;
    sc.command = std::string(cmd);
    sc.SuppressOutput = true;
    if (std::shared_ptr<ConnectInstance> _snap_conn = g_connection_snapshot()) {
        Py_BEGIN_ALLOW_THREADS
        _snap_conn->WritePacket(sc);
        Py_END_ALLOW_THREADS
    }
    Py_RETURN_NONE;
}

// sendcmd_with_resp(cmd, timeout_ms=5000) -> str | None
// 独有逻辑：同步等待命令响应（origin 与 ToolDelta 的 sendcmd 一致：Player）
static PyObject* prism_sendcmd_with_resp_impl(const char* cmd, int timeout_ms, bool websocket) {
    std::string rid = td_gen_uuid_36();
    // 发送内部要取 g_neoMutex 并调用 Go DLL，释放 GIL 避免阻塞其他 Python 线程
    Py_BEGIN_ALLOW_THREADS
    if (websocket) SendWebSocketCommandNeedResponse((char*)cmd, (char*)rid.c_str());
    else           SendPlayerCommandNeedResponse((char*)cmd, (char*)rid.c_str());
    Py_END_ALLOW_THREADS
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    int wait_slice_ms = kRespWaitSliceMs;
    while (std::chrono::steady_clock::now() < deadline) {
        char* resp = NULL;
        // 同上：释放 GIL 等待命令响应，return 在 Py_END_ALLOW_THREADS 之后。
        // 条件变量驱动，响应到达即被唤醒，无固定轮询步进。
        Py_BEGIN_ALLOW_THREADS
        resp = prism_wait_cmd_response(wait_slice_ms);
        Py_END_ALLOW_THREADS
        if (resp && *resp) return td_take_pystr_and_free(resp);
        if (resp) FreeMem(resp);
    }
    Py_RETURN_NONE;
}

PyObject* prism_sendcmd_with_resp(PyObject* self, PyObject* args) {
    const char* cmd;
    int timeout_ms = 5000;
    if (!PyArg_ParseTuple(args, "s|i", &cmd, &timeout_ms)) return NULL;
    return prism_sendcmd_with_resp_impl(cmd, timeout_ms, false);
}

// sendwscmd_with_resp(cmd, timeout_ms=5000) -> str | None
// 与 ToolDelta 的 sendwscmd 一致：origin 为 WebSocket 身份（AutomationPlayer）
PyObject* prism_sendwscmd_with_resp(PyObject* self, PyObject* args) {
    const char* cmd;
    int timeout_ms = 5000;
    if (!PyArg_ParseTuple(args, "s|i", &cmd, &timeout_ms)) return NULL;
    return prism_sendcmd_with_resp_impl(cmd, timeout_ms, true);
}

// is_cmd_success(cmd, timeout_ms=5000) -> bool
// 独有逻辑：执行命令并判断是否成功
PyObject* prism_is_cmd_success(PyObject* self, PyObject* args) {
    const char* cmd;
    int timeout_ms = 5000;
    if (!PyArg_ParseTuple(args, "s|i", &cmd, &timeout_ms)) return NULL;
    std::string rid = td_gen_uuid_36();
    // 发送内部要取 g_neoMutex 并调用 Go DLL，释放 GIL 避免阻塞其他 Python 线程
    Py_BEGIN_ALLOW_THREADS
    SendWebSocketCommandNeedResponse((char*)cmd, (char*)rid.c_str());
    Py_END_ALLOW_THREADS
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    bool ok = false;
    // 等待切片（ms）。见 prism_wait_cmd_response 说明。
    int wait_slice_ms = kRespWaitSliceMs;
    while (std::chrono::steady_clock::now() < deadline) {
        char* resp = NULL;
        // 等待期间释放 GIL（ConsumeCommandResponseCB / 条件变量等待都是纯 C 调用，
        // 不触碰 Python 状态）；所有 return/break 都在 Py_END_ALLOW_THREADS 之后
        Py_BEGIN_ALLOW_THREADS
        resp = prism_wait_cmd_response(wait_slice_ms);
        Py_END_ALLOW_THREADS
        if (resp && *resp) {
            Json::Reader r;
            Json::Value root;
            if (r.parse(resp, root)) {
                if (root.isMember("SuccessCount")) ok = root["SuccessCount"].asInt() > 0;
                else if (root.isMember("success")) ok = root["success"].asBool();
                // 字段缺失时不能乐观地判成功：上游 isCmdSuccess 是 bool(SuccessCount)，
                // 取不到即视为失败（旧实现这里恒 true，会把被服务端拒绝的命令报成成功）。
                else ok = false;
            }
            FreeMem(resp);
            break;
        }
        if (resp) FreeMem(resp);
    }
    return PyBool_FromLong((long)ok);
}

// send_targeted(player, text) — 只给指定玩家发一条消息（tellraw 格式）
// 与 engine.message 不同：engine 用 Text 包，本函数用 tellraw 命令
PyObject* prism_send_targeted(PyObject* self, PyObject* args) {
    const char* player; const char* text;
    if (!PyArg_ParseTuple(args, "ss", &player, &text)) return NULL;
    std::string cmd = "tellraw ";
    // 与 ToolDelta say_to → sendwocmd("tellraw " + to_player_selector(player)) 对齐
    cmd += td_player_selector(player);
    cmd += " {\"rawtext\":[{\"text\":\"";
    cmd += td_escape_json_str(text); cmd += "\"}]}";
    SettingsCommand sc; sc.command = cmd; sc.SuppressOutput = true;
    if (std::shared_ptr<ConnectInstance> _snap_conn = g_connection_snapshot()) {
        Py_BEGIN_ALLOW_THREADS
        _snap_conn->WritePacket(sc);
        Py_END_ALLOW_THREADS
    }
    Py_RETURN_NONE;
}

// send_chat(target, message) — 给指定玩家或选择器发聊天消息（tellraw 格式）
static PyObject* prism_send_chat(PyObject* self, PyObject* args) {
    const char* target; const char* message;
    if (!PyArg_ParseTuple(args, "ss", &target, &message)) return NULL;
    std::string cmd = "tellraw ";
    cmd += target; cmd += " {\"rawtext\":[{\"text\":\""; cmd += td_escape_json_str(message); cmd += "\"}]}";
    SettingsCommand sc; sc.command = cmd; sc.SuppressOutput = true;
    if (std::shared_ptr<ConnectInstance> _snap_conn = g_connection_snapshot()) {
        Py_BEGIN_ALLOW_THREADS
        _snap_conn->WritePacket(sc);
        Py_END_ALLOW_THREADS
    }
    Py_RETURN_NONE;
}

// send_rich_tellraw(msg) — 发送原生 tellraw 富文本（支持 JSON 样式）
static PyObject* prism_send_rich_tellraw(PyObject* self, PyObject* args) {
    const char* msg;
    if (!PyArg_ParseTuple(args, "s", &msg)) return NULL;
    std::string cmd = "tellraw @a ";
    cmd += msg;
    SettingsCommand sc; sc.command = cmd; sc.SuppressOutput = true;
    if (std::shared_ptr<ConnectInstance> _snap_conn = g_connection_snapshot()) {
        Py_BEGIN_ALLOW_THREADS
        _snap_conn->WritePacket(sc);
        Py_END_ALLOW_THREADS
    }
    Py_RETURN_NONE;
}

// send_lines(player, text, maxLines=50) — 把长文本按换行逐条发送
static PyObject* prism_send_lines(PyObject* self, PyObject* args) {
    const char* player; const char* text; int maxLines = 50;
    if (!PyArg_ParseTuple(args, "ss|i", &player, &text, &maxLines)) return NULL;
    std::stringstream ss(text);
    std::string line;
    int count = 0;
    while (std::getline(ss, line)) {
        if (line.empty()) continue;
        if (count >= maxLines) {
            std::string hint = "仅显示前" + std::to_string(maxLines) + "行";
            std::string cmd = "tellraw ";
            cmd += player; cmd += " {\"rawtext\":[{\"text\":\""; cmd += td_escape_json_str(hint.c_str()); cmd += "\"}]}";
            SettingsCommand sc; sc.command = cmd; sc.SuppressOutput = true;
            if (std::shared_ptr<ConnectInstance> _snap_conn = g_connection_snapshot()) {
                Py_BEGIN_ALLOW_THREADS
                _snap_conn->WritePacket(sc);
                Py_END_ALLOW_THREADS
            }
            break;
        }
        std::string cmd = "tellraw ";
        cmd += player; cmd += " {\"rawtext\":[{\"text\":\""; cmd += td_escape_json_str(line.c_str()); cmd += "\"}]}";
        SettingsCommand sc; sc.command = cmd; sc.SuppressOutput = true;
        if (std::shared_ptr<ConnectInstance> _snap_conn = g_connection_snapshot()) {
            Py_BEGIN_ALLOW_THREADS
            _snap_conn->WritePacket(sc);
            Py_END_ALLOW_THREADS
        }
        count++;
    }
    Py_RETURN_NONE;
}

// player_title(target, title, subtitle="") — 给玩家显示大标题 + 副标题
static PyObject* prism_player_title(PyObject* self, PyObject* args) {
    const char* target; const char* title; const char* subtitle = "";
    if (!PyArg_ParseTuple(args, "ss|s", &target, &title, &subtitle)) return NULL;
    std::string cmd = "titleraw ";
    cmd += target; cmd += " title {\"rawtext\":[{\"text\":\""; cmd += td_escape_json_str(title); cmd += "\"}]}";
    SettingsCommand sc; sc.command = cmd; sc.SuppressOutput = true;
    if (std::shared_ptr<ConnectInstance> _snap_conn = g_connection_snapshot()) {
        Py_BEGIN_ALLOW_THREADS
        _snap_conn->WritePacket(sc);
        Py_END_ALLOW_THREADS
    }
    if (subtitle && *subtitle) {
        std::string cmd2 = "titleraw ";
        cmd2 += target; cmd2 += " subtitle {\"rawtext\":[{\"text\":\""; cmd2 += td_escape_json_str(subtitle); cmd2 += "\"}]}";
        SettingsCommand sc2; sc2.command = cmd2; sc2.SuppressOutput = true;
        if (std::shared_ptr<ConnectInstance> _snap_conn = g_connection_snapshot()) {
            Py_BEGIN_ALLOW_THREADS
            _snap_conn->WritePacket(sc2);
            Py_END_ALLOW_THREADS
        }
    }
    Py_RETURN_NONE;
}

// actionbar(target, bar) — 给玩家显示动作栏消息
static PyObject* prism_actionbar(PyObject* self, PyObject* args) {
    const char* target; const char* bar;
    if (!PyArg_ParseTuple(args, "ss", &target, &bar)) return NULL;
    std::string cmd = "titleraw ";
    cmd += target; cmd += " actionbar {\"rawtext\":[{\"text\":\""; cmd += td_escape_json_str(bar); cmd += "\"}]}";
    SettingsCommand sc; sc.command = cmd; sc.SuppressOutput = true;
    if (std::shared_ptr<ConnectInstance> _snap_conn = g_connection_snapshot()) {
        Py_BEGIN_ALLOW_THREADS
        _snap_conn->WritePacket(sc);
        Py_END_ALLOW_THREADS
    }
    Py_RETURN_NONE;
}

//  读取玩家与游戏数据

// 参数转整数。协议里 Parameters 全是字符串（"42"/"-3"），也可能是 JSON 整数。
// 必须整串匹配：否则 "Steve123" 会被误读成 123（玩家名里带数字很常见）。
static bool prism_param_to_int(const Json::Value& v, long& out) {
    if (v.isIntegral()) { out = (long)v.asInt64(); return true; }
    if (!v.isString()) return false;
    std::string s = v.asString();
    const size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return false;
    const size_t e = s.find_last_not_of(" \t\r\n");
    std::string t = s.substr(b, e - b + 1);
    char* end = NULL;
    long v64 = strtol(t.c_str(), &end, 10);
    if (end == t.c_str() || (end && *end)) return false;
    out = v64;
    return true;
}

// 文本里取第一个整数（仅在服务端只回格式化文本、没有 Parameters 时使用）。
static bool prism_scan_text_int(const std::string& text, long& out) {
    const char* p = text.c_str();
    while (*p) {
        const bool neg = (*p == '-' && *(p + 1) >= '0' && *(p + 1) <= '9');
        if ((*p >= '0' && *p <= '9') || neg) {
            char* end = NULL;
            long v = strtol(p, &end, 10);
            if (end != p) { out = v; return true; }
        }
        p++;
    }
    return false;
}

// get_score(scb_name, target, timeout_ms=5000) -> int | None
PyObject* prism_get_score(PyObject* self, PyObject* args) {
    const char* scb; const char* target; int timeout_ms = 5000;
    if (!PyArg_ParseTuple(args, "ss|i", &scb, &target, &timeout_ms)) return NULL;
    // 用 std::string 拼接：原 char[512] + snprintf 对超长输入会静默截断成残缺命令
    std::string cmd = std::string("scoreboard players test ") + target + " " + scb + " 0 0";
    std::string rid = td_gen_uuid_36();
    // 发送内部要取 g_neoMutex 并调用 Go DLL，释放 GIL 避免阻塞其他 Python 线程
    Py_BEGIN_ALLOW_THREADS
    SendWebSocketCommandNeedResponse((char*)cmd.c_str(), (char*)rid.c_str());
    Py_END_ALLOW_THREADS
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    // 等待切片（ms）。见 prism_wait_cmd_response 说明。
    int wait_slice_ms = kRespWaitSliceMs;
    while (std::chrono::steady_clock::now() < deadline) {
        char* resp = NULL;
        // 等待期间释放 GIL（ConsumeCommandResponseCB / 条件变量等待都是纯 C 调用，
        // 不触碰 Python 状态）；所有 return/break 都在 Py_END_ALLOW_THREADS 之后
        Py_BEGIN_ALLOW_THREADS
        resp = prism_wait_cmd_response(wait_slice_ms);
        Py_END_ALLOW_THREADS
        if (resp && *resp) {
            Json::Reader r; Json::Value root;
            long score = 0; bool found = false;
            if (r.parse(resp, root)) {
                const Json::Value* msgs = td_cmd_messages(root);
                for (Json::ArrayIndex i = 0; msgs && i < msgs->size() && !found; i++) {
                    const Json::Value& m = (*msgs)[i];
                    const std::string msg = td_msg_text(m);
                    // 与 ToolDelta 相同的三类失败：记分板不存在 / 目标无项 / 无该分数
                    if (msg.find("commands.scoreboard.objectiveNotFound") != std::string::npos ||
                        msg.find("commands.scoreboard.players.list.player.empty") != std::string::npos ||
                        msg.find("commands.scoreboard.players.score.notFound") != std::string::npos) {
                        FreeMem(resp);
                        Py_RETURN_NONE;
                    }
                    const Json::Value* params = td_msg_params(m);
                    if (params) {
                        // Parameters 中只有分数是整数，其余是目标名 / 区间，故首个整数即分数。
                        for (Json::ArrayIndex k = 0; k < params->size(); k++) {
                            if (prism_param_to_int((*params)[k], score)) { found = true; break; }
                        }
                    } else if (prism_scan_text_int(msg, score)) {
                        found = true;   // 没有参数时退回扫文本（旧服务端兼容）
                    }
                }
                if (!found && !msgs && root.isMember("output") && root["output"].isString())
                    found = prism_scan_text_int(root["output"].asString(), score);
            }
            FreeMem(resp);
            if (!found) Py_RETURN_NONE;
            return PyLong_FromLong(score);
        }
        if (resp) FreeMem(resp);
    }
    Py_RETURN_NONE;
}

// get_multi_score(target, timeout_ms=5000) -> dict
// 独有逻辑：构造 scoreboard list 命令 + 等待响应 + 解析多记分板
PyObject* prism_get_multi_score(PyObject* self, PyObject* args) {
    const char* target; int timeout_ms = 5000;
    if (!PyArg_ParseTuple(args, "s|i", &target, &timeout_ms)) return NULL;
    // 用 std::string 拼接：原 char[512] + snprintf 对超长输入会静默截断成残缺命令
    std::string cmd = std::string("scoreboard players list ") + target;
    std::string rid = td_gen_uuid_36();
    // 发送内部要取 g_neoMutex 并调用 Go DLL，释放 GIL 避免阻塞其他 Python 线程
    Py_BEGIN_ALLOW_THREADS
    SendWebSocketCommandNeedResponse((char*)cmd.c_str(), (char*)rid.c_str());
    Py_END_ALLOW_THREADS
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    PyObject* result = PyDict_New();
    // PyDict_New 失败时 MemoryError 已置位，必须直接返回 NULL：原实现继续往下走，
    // PyDict_GetItemString(NULL, ...) / PyDict_SetItemString(NULL, ...) 在 OOM 下
    // 解引用空指针直接崩进程。
    if (!result) return NULL;
    // 等待切片（ms）。见 prism_wait_cmd_response 说明。
    int wait_slice_ms = kRespWaitSliceMs;
    while (std::chrono::steady_clock::now() < deadline) {
        char* resp = NULL;
        // 等待期间释放 GIL（ConsumeCommandResponseCB / 条件变量等待都是纯 C 调用，
        // 不触碰 Python 状态）；所有 return/break 都在 Py_END_ALLOW_THREADS 之后
        Py_BEGIN_ALLOW_THREADS
        resp = prism_wait_cmd_response(wait_slice_ms);
        Py_END_ALLOW_THREADS
        if (resp && *resp) {
            Json::Reader r; Json::Value root;
            if (r.parse(resp, root)) {
                const Json::Value* msgs = td_cmd_messages(root);
                std::string currentPlayer;
                for (Json::ArrayIndex i = 0; msgs && i < msgs->size(); i++) {
                    const Json::Value& m = (*msgs)[i];
                    const std::string message = td_msg_text(m);
                    const Json::Value* params = td_msg_params(m);
                    // 消息可能带颜色/占位前缀（"§a%commands..."），故用子串匹配。
                    if (message.find("commands.scoreboard.players.list.player.count") != std::string::npos) {
                        if (params && params->size() >= 2 && (*params)[1].isString()) {
                            const std::string name = (*params)[1].asString();
                            // 离线玩家名只是占位标记，不能当成真实玩家键
                            if (name != "commands.scoreboard.players.offlinePlayerName")
                                currentPlayer = name;
                            else
                                currentPlayer.clear();
                        }
                    } else if (message.find("commands.scoreboard.players.list.player.entry") != std::string::npos) {
                        if (!params || params->size() < 3 || currentPlayer.empty()) continue;
                        // Parameters 全是字符串：先按 upstream 口径取 [0]，失败再扫首个整数。
                        long score = 0;
                        if (!prism_param_to_int((*params)[0], score)) {
                            bool ok = false;
                            for (Json::ArrayIndex k = 0; k < params->size(); k++)
                                if (prism_param_to_int((*params)[k], score)) { ok = true; break; }
                            if (!ok) continue;
                        }
                        const std::string scoreName = (*params)[2].isString()
                            ? (*params)[2].asString() : std::string();
                        if (scoreName.empty()) continue;
                        PyObject* inner = PyDict_GetItemString(result, currentPlayer.c_str()); // borrowed
                        PyObject* own = NULL;
                        if (!inner) {
                            own = PyDict_New();
                            if (!own) continue;
                            if (PyDict_SetItemString(result, currentPlayer.c_str(), own) != 0) {
                                Py_DECREF(own);
                                continue;
                            }
                            inner = own;
                        }
                        // PyDict_SetItemString 不窃取 value 引用，需自行 DECREF
                        PyObject* sv = PyLong_FromLong(score);
                        if (sv) { PyDict_SetItemString(inner, scoreName.c_str(), sv); Py_DECREF(sv); }
                        Py_XDECREF(own);
                    }
                }
            }
            FreeMem(resp);
            break;
        }
        if (resp) FreeMem(resp);
    }
    return result;
}

// set_score(board, target, score) — 写入记分板
// 独有逻辑：构造 scoreboard players set 命令
static PyObject* prism_set_score(PyObject* self, PyObject* args) {
    const char* board; const char* target; long score;
    if (!PyArg_ParseTuple(args, "ssl", &board, &target, &score)) return NULL;
    // 用 std::string 拼接：原 char[512] + snprintf 对超长输入会静默截断成残缺命令
    CommandRequest req;
    req.command = std::string("scoreboard players set ") + target + " " + board + " " + std::to_string(score);
    req.RandomUUID = td_gen_uuid_16();
    if (std::shared_ptr<ConnectInstance> _snap_conn = g_connection_snapshot()) {
        Py_BEGIN_ALLOW_THREADS
        _snap_conn->WritePacket(req);
        Py_END_ALLOW_THREADS
    }
    Py_RETURN_NONE;
}

// get_target(selector, timeout_ms=5000) -> list[str]
// 独有逻辑：构造 testfor 命令 + 等待响应 + 解析玩家名数组
PyObject* prism_get_target(PyObject* self, PyObject* args) {
    const char* selector; int timeout_ms = 5000;
    if (!PyArg_ParseTuple(args, "s|i", &selector, &timeout_ms)) return NULL;
    // 用 std::string 拼接：原 char[512] + snprintf 对超长输入会静默截断成残缺命令
    std::string cmd = std::string("testfor ") + selector;
    std::string rid = td_gen_uuid_36();
    // 发送内部要取 g_neoMutex 并调用 Go DLL，释放 GIL 避免阻塞其他 Python 线程
    Py_BEGIN_ALLOW_THREADS
    SendWebSocketCommandNeedResponse((char*)cmd.c_str(), (char*)rid.c_str());
    Py_END_ALLOW_THREADS
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    PyObject* list = PyList_New(0);
    // PyList_New 失败（MemoryError 已置位）必须直接返回 NULL：原实现让 lambda 与
    // 结尾的 return list 都拿到 NULL，PyList_Append(NULL, ...) 在 OOM 下崩进程。
    if (!list) return NULL;
    // 等待切片（ms）。见 prism_wait_cmd_response 说明。
    int wait_slice_ms = kRespWaitSliceMs;
    // PyList_Append 不窃取引用：必须用临时变量 + DECREF，否则每个元素泄漏一个 str 对象
    auto append_str = [list](const std::string& s) {
        if (s.empty()) return;
        PyObject* v = PyUnicode_FromString(s.c_str());
        if (!v) return;
        PyList_Append(list, v);
        Py_DECREF(v);
    };
    while (std::chrono::steady_clock::now() < deadline) {
        char* resp = NULL;
        // 等待期间释放 GIL（ConsumeCommandResponseCB / 条件变量等待都是纯 C 调用，
        // 不触碰 Python 状态）；所有 return/break 都在 Py_END_ALLOW_THREADS 之后
        Py_BEGIN_ALLOW_THREADS
        resp = prism_wait_cmd_response(wait_slice_ms);
        Py_END_ALLOW_THREADS
        if (resp && *resp) {
            Json::Reader r; Json::Value root;
            if (r.parse(resp, root)) {
                // 与 upstream getTarget 一致：只有命令成功时 OutputMessages[0].Parameters[0]
                // 才是命中列表（"A, B, C"）；失败（含选择器语法错误）一律返回空列表。
                const Json::Value* msgs = td_cmd_messages(root);
                const bool success = root.isMember("SuccessCount") && root["SuccessCount"].isIntegral()
                                     && root["SuccessCount"].asInt64() > 0;
                if (success && msgs && msgs->size() > 0) {
                    const Json::Value* params = td_msg_params((*msgs)[0]);
                    if (params && params->size() > 0 && (*params)[0].isString()) {
                        const std::string names = (*params)[0].asString();
                        size_t start = 0;
                        while (start <= names.size()) {
                            const size_t comma = names.find(',', start);
                            std::string name = (comma == std::string::npos)
                                ? names.substr(start) : names.substr(start, comma - start);
                            // 逗号后通常还有空格，去掉首尾空白
                            const size_t b = name.find_first_not_of(" \t");
                            const size_t e = name.find_last_not_of(" \t");
                            if (b != std::string::npos) append_str(name.substr(b, e - b + 1));
                            if (comma == std::string::npos) break;
                            start = comma + 1;
                        }
                    }
                }
            }
            FreeMem(resp);
            break;
        }
        if (resp) FreeMem(resp);
    }
    return list;
}

// get_item(target, item_name, specialID=0, timeout_ms=5000) -> int
// 独有逻辑：构造 clear 命令 + 等待响应 + 解析数量
PyObject* prism_get_item(PyObject* self, PyObject* args) {
    const char* target; const char* item_name; int specialID = 0; int timeout_ms = 5000;
    if (!PyArg_ParseTuple(args, "ss|ii", &target, &item_name, &specialID, &timeout_ms)) return NULL;
    // 用 std::string 拼接（原 char[512] + snprintf 对超长输入会静默截断成残缺命令）。
    // specialID 按实参下发，不再硬编码 0；specialID = -1 是 MC 约定的「任意特殊值」。
    std::string cmd = std::string("clear ") + target + " " + item_name + " "
        + std::to_string(specialID) + " 0";
    std::string rid = td_gen_uuid_36();
    // 发送内部要取 g_neoMutex 并调用 Go DLL，释放 GIL 避免阻塞其他 Python 线程
    Py_BEGIN_ALLOW_THREADS
    SendWebSocketCommandNeedResponse((char*)cmd.c_str(), (char*)rid.c_str());
    Py_END_ALLOW_THREADS
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    long count = 0;
    // 等待切片（ms）。见 prism_wait_cmd_response 说明。
    int wait_slice_ms = kRespWaitSliceMs;
    while (std::chrono::steady_clock::now() < deadline) {
        char* resp = NULL;
        // 等待期间释放 GIL（ConsumeCommandResponseCB / 条件变量等待都是纯 C 调用，
        // 不触碰 Python 状态）；所有 return/break 都在 Py_END_ALLOW_THREADS 之后
        Py_BEGIN_ALLOW_THREADS
        resp = prism_wait_cmd_response(wait_slice_ms);
        Py_END_ALLOW_THREADS
        if (resp && *resp) {
            Json::Reader r; Json::Value root;
            if (r.parse(resp, root)) {
                if (root.isMember("victim")) count = root["victim"].asInt();
                else if (root.isMember("messages") && root["messages"].isArray()) {
                    std::string text;
                    for (Json::ArrayIndex i = 0; i < root["messages"].size(); i++) {
                        Json::Value m = root["messages"][i];
                        if (m.isString()) text += m.asString();
                    }
                    const char* p = text.c_str();
                    while (*p) {
                        if (*p >= '0' && *p <= '9') { char* end = NULL; long v = strtol(p, &end, 10); if (end != p) { count = v; p = end; continue; } }
                        p++;
                    }
                }
            }
            FreeMem(resp);
            break;
        }
        if (resp) FreeMem(resp);
    }
    return PyLong_FromLong(count);
}

// query_player_inventory(selector, timeout_ms=5000) -> str
// 独有逻辑：构造 querytarget 命令 + 等待响应
PyObject* prism_query_player_inventory(PyObject* self, PyObject* args) {
    const char* selector; int timeout_ms = 5000;
    if (!PyArg_ParseTuple(args, "s|i", &selector, &timeout_ms)) return NULL;
    // 用 std::string 拼接：原 char[512] + snprintf 对超长输入会静默截断成残缺命令
    std::string cmd = std::string("querytarget ") + selector;
    std::string rid = td_gen_uuid_36();
    // 发送内部要取 g_neoMutex 并调用 Go DLL，释放 GIL 避免阻塞其他 Python 线程
    Py_BEGIN_ALLOW_THREADS
    SendWebSocketCommandNeedResponse((char*)cmd.c_str(), (char*)rid.c_str());
    Py_END_ALLOW_THREADS
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    // 等待切片（ms）。见 prism_wait_cmd_response 说明。
    int wait_slice_ms = kRespWaitSliceMs;
    while (std::chrono::steady_clock::now() < deadline) {
        char* resp = NULL;
        // 同上：释放 GIL 等待命令响应，return 在 Py_END_ALLOW_THREADS 之后
        Py_BEGIN_ALLOW_THREADS
        resp = prism_wait_cmd_response(wait_slice_ms);
        Py_END_ALLOW_THREADS
        if (resp && *resp) return td_take_pystr_and_free(resp);
        if (resp) FreeMem(resp);
    }
    Py_RETURN_NONE;
}

// get_ticking_area_list(timeout_ms=5000) -> dict
// 独有逻辑：构造 tickingarea list 命令 + 等待响应 + 解析区域信息
PyObject* prism_get_ticking_area_list(PyObject* self, PyObject* args) {
    int timeout_ms = 5000;
    if (!PyArg_ParseTuple(args, "|i", &timeout_ms)) return NULL;
    std::string rid = td_gen_uuid_36();
    Py_BEGIN_ALLOW_THREADS
    SendWebSocketCommandNeedResponse((char*)"tickingarea list all-dimensions", (char*)rid.c_str());
    Py_END_ALLOW_THREADS
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    PyObject* result = PyDict_New();
    // 同 get_multi_score：PyDict_New 失败必须早退，否则 760 行 SetItem 对 NULL 崩。
    if (!result) return NULL;
    // 等待切片（ms）。见 prism_wait_cmd_response 说明。
    int wait_slice_ms = kRespWaitSliceMs;
    while (std::chrono::steady_clock::now() < deadline) {
        char* resp = NULL;
        // 等待期间释放 GIL（ConsumeCommandResponseCB / 条件变量等待都是纯 C 调用，
        // 不触碰 Python 状态）；所有 return/break 都在 Py_END_ALLOW_THREADS 之后
        Py_BEGIN_ALLOW_THREADS
        resp = prism_wait_cmd_response(wait_slice_ms);
        Py_END_ALLOW_THREADS
        if (resp && *resp) {
            Json::Reader r; Json::Value root;
            if (r.parse(resp, root)) {
                // ⚠ 必须用 const 引用：Json::Value 的拷贝构造是**深拷贝**，
                // 这里原来把整个 messages 数组先拷一份、每个元素再拷一份，
                // 命令输出越长拷越多（这条路径在每次查维度名时都跑）。
                const Json::Value& msgs = root.isMember("messages") ? root["messages"] : root;
                if (msgs.isArray()) {
                    for (Json::ArrayIndex i = 0; i < msgs.size(); i++) {
                        const Json::Value& m = msgs[i];
                        std::string text = m.isString() ? m.asString() : (m.isObject() && m.isMember("message") ? m["message"].asString() : "");
                        if (text.find("%dimension.dimensionName") == std::string::npos) continue;
                        size_t sep = text.find(": \n");
                        if (sep == std::string::npos) continue;
                        std::string dimName = text.substr(0, sep);
                        if (dimName.find("%dimension.dimensionName") == 0) dimName = dimName.substr(strlen("%dimension.dimensionName"));
                        std::string entries = text.substr(sep + 3);
                        size_t pos = 0;
                        while (pos < entries.size()) {
                            size_t nl = entries.find('\n', pos);
                            std::string line = (nl == std::string::npos) ? entries.substr(pos) : entries.substr(pos, nl - pos);
                            pos = (nl == std::string::npos) ? entries.size() : nl + 1;
                            size_t s = line.find_first_not_of(" \t\r");
                            size_t e = line.find_last_not_of(" \t\r");
                            if (s == std::string::npos) continue;
                            line = line.substr(s, e - s + 1);
                            if (line.size() < 2 || line[0] != '-') continue;
                            line = line.substr(1);
                            size_t ce = line.find(": ");
                            if (ce == std::string::npos) continue;
                            std::string name = line.substr(0, ce);
                            std::string coord = line.substr(ce + 2);
                            double sx = 0, sz = 0, ex = 0, ez = 0;
                            if (sscanf(coord.c_str(), "(%lf, %lf) to (%lf, %lf)", &sx, &sz, &ex, &ez) == 4) {
                                PyObject* info = PyDict_New();
                                if (!info) continue;
                                // PyDict_SetItemString 不窃取 value 引用，逐项用临时变量 + DECREF
                                PyObject* v_dim = PyUnicode_FromString(dimName.c_str());
                                if (v_dim) { PyDict_SetItemString(info, "dimension", v_dim); Py_DECREF(v_dim); }
                                PyObject* v_sx = PyFloat_FromDouble(sx);
                                if (v_sx) { PyDict_SetItemString(info, "start_x", v_sx); Py_DECREF(v_sx); }
                                PyObject* v_sz = PyFloat_FromDouble(sz);
                                if (v_sz) { PyDict_SetItemString(info, "start_z", v_sz); Py_DECREF(v_sz); }
                                PyObject* v_ex = PyFloat_FromDouble(ex);
                                if (v_ex) { PyDict_SetItemString(info, "end_x", v_ex); Py_DECREF(v_ex); }
                                PyObject* v_ez = PyFloat_FromDouble(ez);
                                if (v_ez) { PyDict_SetItemString(info, "end_z", v_ez); Py_DECREF(v_ez); }
                                PyDict_SetItemString(result, name.c_str(), info);
                                Py_DECREF(info);
                            }
                        }
                    }
                }
            }
            FreeMem(resp);
            break;
        }
        if (resp) FreeMem(resp);
    }
    return result;
}

// get_block_name(x, y, z) -> str | None
// 独有逻辑：组合 GetBlockRuntimeIDByBlockPos + GetBlockPosition 两步查询
PyObject* prism_get_block_name(PyObject* self, PyObject* args) {
    long long x, y, z;
    if (!PyArg_ParseTuple(args, "LLL", &x, &y, &z)) return NULL;
    // 阻塞：本 16³ 子区块缓存未命中时同步拉取（RequestBlocks）。必须释放 GIL。
    int32_t rid = 0;
    Py_BEGIN_ALLOW_THREADS
    rid = GetBlockRuntimeIDByBlockPos((int64_t)x, (int64_t)y, (int64_t)z);
    Py_END_ALLOW_THREADS
    if (rid < 0) Py_RETURN_NONE;
    char* name = GetBlockPosition(rid);
    return td_take_pystr_and_free(name);
}

// 机器人自己是否叫 name。StartGame 只把本地玩家写进 g_local，实体表里没有
static bool prism_is_bot_name(const char* name) {
    if (!name || !*name) return false;
    // 快路径：直接比 NeoLib 的本地名字快照，不再每次构造/解析基础信息 JSON。
    char* local = NeoGetLocalPlayerName();
    if (!local) return false;
    const bool match = (std::string(local) == name);
    FreeMem(local);
    return match;
}

// get_player_pos(target) -> dict{x,y,z,dimension,yaw} | None
// 独有逻辑：按名字查找玩家 + 返回含 dimension 的 dict（neolib 无此格式）
PyObject* prism_get_player_pos(PyObject* self, PyObject* args) {
    const char* target;
    if (!PyArg_ParseTuple(args, "s", &target)) return NULL;
    if (prism_is_bot_name(target)) {
        // 自己：实体表查不到，直接读本地玩家状态；朝向由 GetPlayerYaw 给出
        char* pos = GetPlayerPos();
        if (!pos || !*pos) { if (pos) FreeMem(pos); Py_RETURN_NONE; }
        Json::Reader r; Json::Value root;
        PyObject* d = PyDict_New();
        if (!d) { FreeMem(pos); return NULL; }
        if (r.parse(pos, root)) {
            double x = root.isMember("x") ? root["x"].asDouble() : 0.0;
            double y = root.isMember("y") ? root["y"].asDouble() : 0.0;
            double z = root.isMember("z") ? root["z"].asDouble() : 0.0;
            int dim = root.isMember("dimension") ? root["dimension"].asInt() : 0;
            PyObject* vx = PyFloat_FromDouble(x);
            if (vx) { PyDict_SetItemString(d, "x", vx); Py_DECREF(vx); }
            PyObject* vy = PyFloat_FromDouble(y);
            if (vy) { PyDict_SetItemString(d, "y", vy); Py_DECREF(vy); }
            PyObject* vz = PyFloat_FromDouble(z);
            if (vz) { PyDict_SetItemString(d, "z", vz); Py_DECREF(vz); }
            PyObject* vd = PyLong_FromLong(dim);
            if (vd) { PyDict_SetItemString(d, "dimension", vd); Py_DECREF(vd); }
            PyObject* vyaw = PyFloat_FromDouble(GetPlayerYaw());
            if (vyaw) { PyDict_SetItemString(d, "yaw", vyaw); Py_DECREF(vyaw); }
        }
        FreeMem(pos);
        return d;
    }
    char* uuid = GetPlayerByName((char*)target);
    if (!uuid || !*uuid) { if (uuid) FreeMem(uuid); Py_RETURN_NONE; }
    int64_t uid = PlayerEntityUniqueID(uuid);
    FreeMem(uuid);
    char* pos = GetEntityPos(uid);
    if (!pos || !*pos) { if (pos) FreeMem(pos); Py_RETURN_NONE; }
    // 朝向单独取：GetEntityRot 的 JSON 里 yaw 与坐标分开，解析失败按 0
    double yaw = 0.0;
    if (char* rot = GetEntityRot(uid)) {
        if (*rot) {
            Json::Reader rr; Json::Value rootr;
            if (rr.parse(rot, rootr) && rootr.isMember("yaw") && rootr["yaw"].isNumeric())
                yaw = rootr["yaw"].asDouble();
        }
        FreeMem(rot);
    }
    Json::Reader r; Json::Value root;
    PyObject* d = PyDict_New();
    // PyDict_New 失败必须早退：原实现继续走 4 次 PyDict_SetItemString(d, ...)。
    if (!d) { FreeMem(pos); return NULL; }
    if (r.parse(pos, root)) {
        double x = root.isMember("x") ? root["x"].asDouble() : 0.0;
        double y = root.isMember("y") ? root["y"].asDouble() : 0.0;
        double z = root.isMember("z") ? root["z"].asDouble() : 0.0;
        int dim = root.isMember("dimension") ? root["dimension"].asInt() : 0;
        // PyDict_SetItemString 不窃取 value 引用，逐项用临时变量 + DECREF
        PyObject* vx = PyFloat_FromDouble(x);
        if (vx) { PyDict_SetItemString(d, "x", vx); Py_DECREF(vx); }
        PyObject* vy = PyFloat_FromDouble(y);
        if (vy) { PyDict_SetItemString(d, "y", vy); Py_DECREF(vy); }
        PyObject* vz = PyFloat_FromDouble(z);
        if (vz) { PyDict_SetItemString(d, "z", vz); Py_DECREF(vz); }
        PyObject* vd = PyLong_FromLong(dim);
        if (vd) { PyDict_SetItemString(d, "dimension", vd); Py_DECREF(vd); }
        PyObject* vyaw = PyFloat_FromDouble(yaw);
        if (vyaw) { PyDict_SetItemString(d, "yaw", vyaw); Py_DECREF(vyaw); }
    }
    FreeMem(pos);
    return d;
}

//  玩家查询与操作

// is_op(playername) -> bool
// 便捷函数：底层调用 GetPlayerByName + PlayerIsOP，但返回简单 bool
// 语义对齐上游 ToolDelta game_utils.is_op：
//   玩家表里查不到这个人时**抛 ValueError**，而不是静默返回 False。
//   「查不到」≠「不是 OP」——刚进服 PlayerList 未到时真管理员会被读成 False，
//   上层会把正常开局误拦。上游抛异常，插件侧统一转成「未知(None)」。
PyObject* prism_is_op(PyObject* self, PyObject* args) {
    const char* name;
    if (!PyArg_ParseTuple(args, "s", &name)) return NULL;
    // 机器人自己：玩家表里可能查不到（PlayerList 未到 / 服务端改过名），
    // 走本地玩家能力位，否则 is_op(robot_name) 会恒返回 False。
    if (prism_is_bot_name(name)) {
        const int local = GetClientIsOp();
        if (local >= 0) return PyBool_FromLong((long)local);
        // 187 包还没到：退回玩家表，查不到按「判断不了」抛 ValueError。
    }
    char* uuid = GetPlayerByName((char*)name);
    if (!uuid || !*uuid) {
        if (uuid) FreeMem(uuid);
        PyErr_Format(PyExc_ValueError, "玩家 %s 不存在", name);
        return NULL;
    }
    GoUint8 op = PlayerIsOP(uuid);
    FreeMem(uuid);
    return PyBool_FromLong((long)op);
}

// get_player_name(uuid) -> str | None
// 独有逻辑：调用 PlayerName(uuid)，neolib 无同等函数
static PyObject* prism_get_player_name(PyObject* self, PyObject* args) {
    const char* uuid;
    if (!PyArg_ParseTuple(args, "s", &uuid)) return NULL;
    char* name = PlayerName((char*)uuid);
    return td_take_pystr_and_free(name);
}

// get_pos_xyz(playername|None) -> (x,y,z) | None
// 独有逻辑：按名字查找玩家 + GetEntityPos，对自己用 GetPlayerPos
PyObject* prism_get_pos_xyz(PyObject* self, PyObject* args) {
    const char* name = NULL;
    if (!PyArg_ParseTuple(args, "|z", &name)) return NULL;
    if (name == NULL || name[0] == '\0') {
        char* pos = GetPlayerPos();
        PyObject* r = td_parse_pos_json_to_tuple(pos);
        if (pos) FreeMem(pos);
        return r;
    }
    if (prism_is_bot_name(name)) {
        // 机器人自己的名字在玩家列表里查不到 uuid：直接读本地状态，
        // 否则 getPosXYZ(bot_name) 恒返回 None。
        char* pos = GetPlayerPos();
        PyObject* r = td_parse_pos_json_to_tuple(pos);
        if (pos) FreeMem(pos);
        return r;
    }
    char* uuid = GetPlayerByName((char*)name);
    if (!uuid || !*uuid) { if (uuid) FreeMem(uuid); Py_RETURN_NONE; }
    int64_t uid = PlayerEntityUniqueID(uuid);
    FreeMem(uuid);
    char* pos = GetEntityPos(uid);
    PyObject* r = td_parse_pos_json_to_tuple(pos);
    if (pos) FreeMem(pos);
    return r;
}

// get_player_list() -> list[str]
// 独有逻辑：调用 GetAllOnlinePlayers + 解析 JSON 返回 list[str]（neolib 返回原始 JSON）
PyObject* prism_get_player_list(PyObject* self, PyObject* args) {
    (void)self; (void)args;
    char* data = GetAllOnlinePlayers();
    if (!data) return PyList_New(0);
    PyObject* list = PyList_New(0);
    // 失败必须早退并释放 data（原实现会让 887 行 PyList_Append(NULL, ...) 崩进程）。
    if (!list) { FreeMem(data); return NULL; }
    Json::Reader r; Json::Value root;
    if (r.parse(data, root)) {
        // 同上：改 const 引用，避免每次列玩家都把整个 JSON 树深拷两遍。
        const Json::Value& arr = root.isArray() ? root : (root.isMember("players") ? root["players"] : root);
        if (arr.isArray()) {
            for (Json::ArrayIndex i = 0; i < arr.size(); i++) {
                const Json::Value& p = arr[i];
                std::string name;
                if (p.isString()) name = p.asString();
                else if (p.isObject() && p.isMember("name")) name = p["name"].asString();
                if (!name.empty()) {
                    // PyList_Append 不窃取引用，需自行 DECREF
                    PyObject* v = PyUnicode_FromString(name.c_str());
                    if (v) { PyList_Append(list, v); Py_DECREF(v); }
                }
            }
        }
    }
    FreeMem(data);
    return list;
}

// player_chat(playername, msg) — 给指定玩家发聊天消息
// 独有逻辑：调用 PlayerChat(uuid, msg)，底层为 PlayerChat C API
PyObject* prism_player_chat(PyObject* self, PyObject* args) {
    const char* name; const char* msg;
    if (!PyArg_ParseTuple(args, "ss", &name, &msg)) return NULL;
    char* uuid = GetPlayerByName((char*)name);
    if (!uuid || !*uuid) { if (uuid) FreeMem(uuid); Py_RETURN_NONE; }
    PlayerChat(uuid, (char*)msg);
    FreeMem(uuid);
    Py_RETURN_NONE;
}

// player_effect(playername, effect, duration, level, particles=true)
// 独有逻辑：构造 effect 命令字符串
PyObject* prism_player_effect(PyObject* self, PyObject* args) {
    const char* name; const char* effect; int duration; int level; int particles = 1;
    if (!PyArg_ParseTuple(args, "ssii|p", &name, &effect, &duration, &level, &particles)) return NULL;
    // 用 std::string 拼接：原 char[512] + snprintf 对超长输入会静默截断成残缺命令
    CommandRequest req;
    req.command = std::string("effect ") + name + " " + effect + " "
        + std::to_string(duration) + " " + std::to_string(level) + " "
        + (particles ? "true" : "false");
    req.RandomUUID = td_gen_uuid_16();
    if (std::shared_ptr<ConnectInstance> _snap_conn = g_connection_snapshot()) {
        Py_BEGIN_ALLOW_THREADS
        _snap_conn->WritePacket(req);
        Py_END_ALLOW_THREADS
    }
    Py_RETURN_NONE;
}

// wait_msg(playername|None, timeout_ms=30000) -> str | None
PyObject* prism_wait_msg(PyObject* self, PyObject* args) {
    const char* player_name = NULL; int timeout_ms = 30000;
    if (!PyArg_ParseTuple(args, "z|i", &player_name, &timeout_ms)) return NULL;
    // 等待期间必须释放 GIL：否则等待中的插件线程会冻结整个 Python 运行时。
    char* chat = NULL;
    Py_BEGIN_ALLOW_THREADS
    chat = NeoWaitPlayerChat(player_name, timeout_ms);
    Py_END_ALLOW_THREADS
    if (chat == NULL) Py_RETURN_NONE;
    PyObject* ret = PyUnicode_FromString(chat);
    FreeMem(chat);
    return ret;
}

// chat_offer(playername, msg) -> bool
// 兼容层 on_text 在派发 ListenChat 之前调用：消息被某个 waitMsg 取走时返回 True，
// 调用方据此跳过插件聊天回调（ToolDelta ConsumeChat 语义）。
PyObject* prism_chat_offer(PyObject* self, PyObject* args) {
    const char* player_name = NULL; const char* msg = NULL;
    if (!PyArg_ParseTuple(args, "ss", &player_name, &msg)) return NULL;
    if (NeoOfferChatToWaiter(player_name, msg)) Py_RETURN_TRUE;
    Py_RETURN_FALSE;
}

// player_count() -> int — 返回在线玩家数量
// 独有逻辑：解析 GetAllOnlinePlayers JSON 返回 int（neolib 返回原始 JSON）
static PyObject* prism_player_count(PyObject* self, PyObject* args) {
    (void)self; (void)args;
    char* data = GetAllOnlinePlayers();
    if (!data) return PyLong_FromLong(0);
    int count = 0;
    Json::Reader r; Json::Value root;
    if (r.parse(data, root)) {
        Json::Value arr = root.isArray() ? root : (root.isMember("players") ? root["players"] : root);
        if (arr.isArray()) count = (int)arr.size();
    }
    FreeMem(data);
    return PyLong_FromLong(count);
}

//  机器人移动控制

// rotate(pitch, yaw) — 直接设置机器人朝向
// 与 engine.add_head_x/add_head_y 不同：engine 是增量调整，本函数是直接设置
static PyObject* prism_rotate(PyObject* self, PyObject* args) {
    double pitch, yaw;
    if (!PyArg_ParseTuple(args, "dd", &pitch, &yaw)) return NULL;
    ClientInstance* ci = g_client_instance;
    if (!ci || !ci->getLocalPlayer()) Py_RETURN_NONE;
    LocalPlayer* lp = ci->getLocalPlayer();
    // runLoopAuthInput 读取，裸写是跨线程数据竞争。
    lp->SetHeadRotationDirect((float)pitch, (float)yaw, (float)yaw);
    Py_RETURN_NONE;
}

// stop_move() — 停止机器人当前移动
// 独有逻辑：清除移动相关 inputData + 重置 MoveVector（engine 无同等函数）
static PyObject* prism_stop_move(PyObject* self, PyObject* args) {
    (void)self; (void)args;
    ClientInstance* ci = g_client_instance;
    if (!ci || !ci->getLocalPlayer()) Py_RETURN_NONE;
    LocalPlayer* lp = ci->getLocalPlayer();
    // 走加锁入口：inputData 同时被网络接收线程 push_back（见 CallbackManager），
    // 直接在这里 erase 是并发改同一个 vector。
    lp->removeInputIf([](PlayerAuthInputData d) {
        return d == UP || d == DOWN || d == LEFT || d == RIGHT ||
               d == UP_LEFT || d == UP_RIGHT ||
               d == ASCEND || d == DESCEND ||
               d == START_SPRINTING || d == STOP_SPRINTING;
    });
    // 读取的姿态状态，裸写是跨线程数据竞争。
    lp->SetMoveVectorDirect(Vec2{ 0.0f, 0.0f });
    Py_RETURN_NONE;}

// move_relative(dx, dy, dz) — 相对当前位置移动（上游 prism game.move 的语义）
static PyObject* prism_move_relative(PyObject* self, PyObject* args) {
    (void)self;
    double dx, dy, dz;
    if (!PyArg_ParseTuple(args, "ddd", &dx, &dy, &dz)) return NULL;
    ClientInstance* ci = g_client_instance;
    if (!ci || !ci->getLocalPlayer()) Py_RETURN_NONE;
    // 租约：下面的 WritePacket 释放 GIL，期间别的 Python 线程可能跑完 engine.disconnect()，
    // 返回后仍要用 lp/ci（SetPosition + 推心跳），无租约即 use-after-free。
    ClientInstance::Lease lease = ci->acquireLease();
    if (!lease) Py_RETURN_NONE;
    LocalPlayer* lp = ci->getLocalPlayer();
    const LocalPlayerSnapshot snap = lp->GetSnapshot();
    if (!snap.available) Py_RETURN_NONE;
    const float tx = (float)(snap.position.x + dx);
    const float ty = (float)(snap.position.y + dy);
    const float tz = (float)(snap.position.z + dz);
    MovePlayer mp;
    mp.EntityRuntimeID = snap.entityRuntimeID;
    mp.Position = Vec3{ tx, ty, tz };
    mp.Pitch = snap.headRotation.x;   // 保持当前视角
    mp.Yaw = snap.headRotation.y;
    mp.HeadYaw = snap.headYaw;
    mp.Mode = 2;                      // teleport
    mp.OnGround = Params::pos_gravity ? snap.onGround : true;
    mp.RiddenRuntimeID = 0;
    mp.Cause = 3;                     // command
    mp.SourceEntityType = 0;
    mp.Tick = (__int64)ci->getTick();
    std::shared_ptr<ConnectInstance> conn = ci->getInstanceShared();
    if (!conn) Py_RETURN_NONE;
    // 释放 GIL：投递可能因高水位背压等待
    Py_BEGIN_ALLOW_THREADS
    conn->WritePacket(mp);
    Py_END_ALLOW_THREADS
    lp->SetPosition(Vec3{ tx, ty, tz }, false);
    ci->updateLocalPlayerStateOnServer();
    Py_RETURN_NONE;
}

//  方块操作

// set_block(x, y, z, name, states="") — 放置一个普通方块
// 独有逻辑：构造 setblock 命令字符串（engine 无同等函数）
static PyObject* prism_set_block(PyObject* self, PyObject* args) {
    long long x, y, z; const char* name; const char* states = "";
    // ⚠ 原格式串 "LLLes|s" 是错的：`es` 在 PyArg_ParseTuple 里是**两个** C 实参
    if (!PyArg_ParseTuple(args, "LLLs|z", &x, &y, &z, &name, &states)) return NULL;
    // 用 std::string 拼接：原 char[1024] + snprintf 对超长输入会静默截断成残缺命令
    CommandRequest req;
    req.command = std::string("setblock ") + std::to_string(x) + " " + std::to_string(y) + " "
        + std::to_string(z) + " " + name;
    if (states && *states) { req.command += " "; req.command += states; }
    req.RandomUUID = td_gen_uuid_16();
    if (std::shared_ptr<ConnectInstance> _snap_conn = g_connection_snapshot()) {
        Py_BEGIN_ALLOW_THREADS
        _snap_conn->WritePacket(req);
        Py_END_ALLOW_THREADS
    }
    Py_RETURN_NONE;
}

// 方块数据读取（name / states / NBT）—— prism game.getBlockData 系列对齐
// ⚠ 与上游的一处**有意偏离**：上游在读取前会把机器人传送到区域上方强制加载区块

// 发一次结构请求并解析 JSON 到 root。成功返回 true；失败（未连接/超时/解析失败/
// success=false）返回 false。内部全程释放 GIL（网络往返可能长达 timeout_ms）。
static bool prism_structure_read(long long x, long long y, long long z,
                                 int sx, int sy, int sz, int timeout_ms,
                                 Json::Value& root_out) {
    char* raw = NULL;
    Py_BEGIN_ALLOW_THREADS
    raw = RequestStructure(x, y, z, sx, sy, sz, NULL, timeout_ms);
    Py_END_ALLOW_THREADS
    if (!raw) return false;                       // 内存分配失败（NeoLib 契约）
    Json::Reader r;
    const bool ok = r.parse(raw, root_out);
    FreeMem(raw);
    return ok && root_out.isObject() && root_out.get("success", false).asBool();
}

// 从已解析的 1x1x1 结构 JSON 提取 (x,y,z) 处的 {name, states, nbt}。
static bool prism_extract_block(const Json::Value& root,
                                long long x, long long y, long long z,
                                std::string& name_out,
                                Json::Value& states_out,
                                Json::Value& nbt_out) {
    name_out.clear();
    states_out = Json::Value(Json::objectValue);
    nbt_out    = Json::Value(Json::objectValue);

    const Json::Value& palette = root["palette"];
    const Json::Value& fg      = root["foreground"];
    if (!palette.isArray() || !fg.isArray() || fg.size() < 1) return false;

    const int pi = fg[0].asInt();
    if (pi < 0 || pi >= (int)palette.size()) return false;   // -1 = 空气

    const Json::Value& pe = palette[pi];
    if (pe.isMember("name") && pe["name"].isString()) name_out = pe["name"].asString();
    if (pe.isMember("states") && pe["states"].isObject()) states_out = pe["states"];

    // 方块实体 NBT：blocks 数组里按绝对坐标找（该数组只含有实体的位置）
    const Json::Value& blocks = root["blocks"];
    if (blocks.isArray()) {
        for (Json::ArrayIndex bi = 0; bi < blocks.size(); bi++) {
            const Json::Value& b = blocks[bi];
            if (b.isObject()
                && b.get("x", Json::Value(Json::nullValue)).asInt64() == x
                && b.get("y", Json::Value(Json::nullValue)).asInt64() == y
                && b.get("z", Json::Value(Json::nullValue)).asInt64() == z
                && b.isMember("nbt") && b["nbt"].isObject()) {
                nbt_out = b["nbt"];
                break;
            }
        }
    }
    return !name_out.empty();
}

// get_block_data(x, y, z, timeout_ms=20000) -> dict{name,states,nbt} | None
// 读单个方块完整数据。空气/未加载区域返回 {"name": ""}（对齐上游空 BlockData，不是错误）；
// None 表示读取失败（未连接/超时）。
static PyObject* prism_get_block_data(PyObject* self, PyObject* args) {
    (void)self;
    long long x, y, z; int timeout_ms = 20000;
    if (!PyArg_ParseTuple(args, "LLL|i", &x, &y, &z, &timeout_ms)) return NULL;
    Json::Value root;
    if (!prism_structure_read(x, y, z, 1, 1, 1, timeout_ms, root)) Py_RETURN_NONE;

    std::string name; Json::Value states, nbt;
    prism_extract_block(root, x, y, z, name, states, nbt);

    PyObject* d = PyDict_New();
    if (!d) return NULL;
    PyObject* v = PyUnicode_FromString(name.c_str());
    if (v) { PyDict_SetItemString(d, "name", v); Py_DECREF(v); }
    // 空 states/nbt 不输出键（对齐上游 omitempty）
    if (states.isObject() && !states.empty()) {
        PyObject* sv = JsonValueToPy(states);
        if (sv) { PyDict_SetItemString(d, "states", sv); Py_DECREF(sv); }
    }
    if (nbt.isObject() && !nbt.empty()) {
        PyObject* nv = JsonValueToPy(nbt);
        if (nv) { PyDict_SetItemString(d, "nbt", nv); Py_DECREF(nv); }
    }
    return d;
}

// get_block_nbt(x, y, z, timeout_ms=20000) -> dict
// 只取方块实体 NBT（命令方块 Command / 箱子物品 / 告示牌文本…）。无实体数据返回 {}。
static PyObject* prism_get_block_nbt(PyObject* self, PyObject* args) {
    (void)self;
    long long x, y, z; int timeout_ms = 20000;
    if (!PyArg_ParseTuple(args, "LLL|i", &x, &y, &z, &timeout_ms)) return NULL;
    Json::Value root;
    if (!prism_structure_read(x, y, z, 1, 1, 1, timeout_ms, root)) Py_RETURN_NONE;
    std::string name; Json::Value states, nbt;
    prism_extract_block(root, x, y, z, name, states, nbt);
    return JsonValueToPy(nbt);   // 空对象 -> {}
}

// get_block_state(x, y, z, timeout_ms=20000) -> dict{name,states} | None
// 只取 名称+方块状态（不含 NBT）。states 两个键恒在（上游 getBlockState 语义）。
static PyObject* prism_get_block_state(PyObject* self, PyObject* args) {
    (void)self;
    long long x, y, z; int timeout_ms = 20000;
    if (!PyArg_ParseTuple(args, "LLL|i", &x, &y, &z, &timeout_ms)) return NULL;
    Json::Value root;
    if (!prism_structure_read(x, y, z, 1, 1, 1, timeout_ms, root)) Py_RETURN_NONE;
    std::string name; Json::Value states, nbt;
    prism_extract_block(root, x, y, z, name, states, nbt);
    PyObject* d = PyDict_New();
    if (!d) return NULL;
    PyObject* v = PyUnicode_FromString(name.c_str());
    if (v) { PyDict_SetItemString(d, "name", v); Py_DECREF(v); }
    PyObject* sv = JsonValueToPy(states);
    if (sv) { PyDict_SetItemString(d, "states", sv); Py_DECREF(sv); }
    return d;
}

// get_region_block_data(x, y, z, sx, sy, sz, timeout_ms=20000) -> dict | None
static PyObject* prism_get_region_block_data(PyObject* self, PyObject* args) {
    (void)self;
    long long x, y, z; int sx, sy, sz; int timeout_ms = 20000;
    if (!PyArg_ParseTuple(args, "LLLiii|i", &x, &y, &z, &sx, &sy, &sz, &timeout_ms)) return NULL;
    if (sx <= 0 || sy <= 0 || sz <= 0) {
        PyErr_SetString(PyExc_ValueError, "get_region_block_data: 区域尺寸必须为正");
        return NULL;
    }
    Json::Value root;
    if (!prism_structure_read(x, y, z, sx, sy, sz, timeout_ms, root)) Py_RETURN_NONE;

    const Json::Value& palette = root["palette"];
    const Json::Value& fg      = root["foreground"];
    const Json::Value& blocks  = root["blocks"];

    // 方块实体 NBT 按绝对坐标建索引
    std::map<std::string, const Json::Value*> nbt_map;
    if (blocks.isArray()) {
        for (Json::ArrayIndex bi = 0; bi < blocks.size(); bi++) {
            const Json::Value& b = blocks[bi];
            if (!b.isObject() || !b.isMember("nbt") || !b["nbt"].isObject()) continue;
            std::string key = std::to_string(b.get("x", 0).asInt64()) + "," +
                              std::to_string(b.get("y", 0).asInt64()) + "," +
                              std::to_string(b.get("z", 0).asInt64());
            nbt_map[key] = &b["nbt"];
        }
    }

    PyObject* out = PyDict_New();
    if (!out) return NULL;
    if (palette.isArray() && fg.isArray()) {
        for (int i = 0; i < (int)fg.size(); i++) {
            const int pi = fg[i].asInt();
            if (pi < 0 || pi >= (int)palette.size()) continue;   // -1 = 空气
            const int rz = i % sz;
            const int ry = (i / sz) % sy;
            // S56：sy/sz 是 int，sy*sz 在大尺寸下会超出 int 范围（有符号溢出，UB）；
            // 溢出为 0 时还会除零（SIGFPE）。用 64 位先算层平面尺寸，
            // 除法的被除数也一并提升，插件传入大尺寸时不再触发 UB。
            const long long plane = static_cast<long long>(sy) * static_cast<long long>(sz);
            const int rx = static_cast<int>(i / plane);
            const long long ax = x + rx, ay = y + ry, az = z + rz;
            const std::string key = std::to_string(ax) + "," + std::to_string(ay) + "," + std::to_string(az);

            const Json::Value& pe = palette[pi];
            PyObject* entry = PyDict_New();
            if (!entry) continue;
            if (pe.isMember("name") && pe["name"].isString()) {
                PyObject* nv = PyUnicode_FromString(pe["name"].asCString());
                if (nv) { PyDict_SetItemString(entry, "name", nv); Py_DECREF(nv); }
            }
            if (pe.isMember("states") && pe["states"].isObject() && !pe["states"].empty()) {
                PyObject* sv = JsonValueToPy(pe["states"]);
                if (sv) { PyDict_SetItemString(entry, "states", sv); Py_DECREF(sv); }
            }
            const auto it = nbt_map.find(key);
            if (it != nbt_map.end() && !it->second->empty()) {
                PyObject* bv = JsonValueToPy(*it->second);
                if (bv) { PyDict_SetItemString(entry, "nbt", bv); Py_DECREF(bv); }
            }
            PyDict_SetItemString(out, key.c_str(), entry);
            Py_DECREF(entry);
        }
    }
    return out;
}

// 方块状态写入（set_block_state）—— 上游 SetBlockState 对齐
// ⚠ 布尔态的输出形式：结构回包的 palette states 是扁平字符串（Byte -> "0"/"1"），

// 惰性构建布尔态键集合（一次性扫注册表，后续调用零开销）。
// ⚠ 必须用 C++11 的 magic static 或 std::call_once，不能用 "static bool inited"
static const std::set<std::string>& prism_bool_state_keys() {
    static const std::set<std::string> keys = [] {
    std::set<std::string> acc;
    // key -> 见过的取值是否始终 ⊆ {"0","1"}
    std::map<std::string, bool> bitlike;
    for (size_t i = 0; i < kBlockRegistryCount; i++) {
        const BlockEntry& e = kBlockRegistry[i];
        if (!e.states || !*e.states) continue;
        Json::Reader r; Json::Value st;
        if (!r.parse(e.states, st) || !st.isObject()) continue;
        for (const auto& k : st.getMemberNames()) {
            const Json::Value& v = st[k];
            bool is01 = false;
            if (v.isBool())   is01 = true;
            else if (v.isInt()) is01 = (v.asInt64() == 0 || v.asInt64() == 1);
            auto it = bitlike.find(k);
            if (it == bitlike.end()) bitlike[k] = is01;
            else it->second = it->second && is01;
        }
    }
    for (const auto& kv : bitlike) {
        if (kv.second) acc.insert(kv.first);
    }
    return acc;
    }();
    return keys;
}

// 合并后的状态表 -> setblock 用的 states 字符串（["k"=v,...]，键排序，
// 对齐 FFM utils.MarshalBlockStates：字符串加引号、布尔 true/false、整数原样）。
// 值编码：kind 's'=字符串 / 'i'=整数 / 'b'=布尔(raw 为 "0"/"1")。
static std::string prism_build_blockstates(
        const std::map<std::string, std::pair<char, std::string>>& merged) {
    std::string out = "[";
    bool first = true;
    for (const auto& kv : merged) {
        if (!first) out += ",";
        first = false;
        out += "\""; out += kv.first; out += "\"=";
        const char kind = kv.second.first;
        const std::string& raw = kv.second.second;
        if (kind == 's') {
            out += "\"";
            for (char c : raw) {          // 状态值是枚举名，不会含引号；防御性转义
                if (c == '"' || c == '\\') out += '\\';
                out += c;
            }
            out += "\"";
        } else if (kind == 'b') {
            out += (raw == "1" ? "true" : "false");
        } else {
            out += raw;
        }
    }
    out += "]";
    return out;
}

// 扁平字符串值分类：布尔键且值 0/1 -> 'b'；纯整数 -> 'i'；其余 -> 's'。
static char prism_classify_state(const std::string& key, const std::string& v,
                                 const std::set<std::string>& bool_keys) {
    if (bool_keys.count(key) && (v == "0" || v == "1")) return 'b';
    if (!v.empty()) {
        size_t p = (v[0] == '-') ? 1 : 0;
        if (p < v.size()) {
            bool digits = true;
            for (; p < v.size(); p++) {
                if (v[p] < '0' || v[p] > '9') { digits = false; break; }
            }
            if (digits) return 'i';
        }
    }
    return 's';
}

// set_block_state(x, y, z, states: dict, timeout_ms=20000) -> bool
// 合并写入方块状态（保留未提及的既有状态与方块实体 NBT）。读失败/方块为空气返回 False。
static PyObject* prism_set_block_state(PyObject* self, PyObject* args) {
    (void)self;
    long long x, y, z; PyObject* states_obj; int timeout_ms = 20000;
    if (!PyArg_ParseTuple(args, "LLLO|i", &x, &y, &z, &states_obj, &timeout_ms)) return NULL;
    if (!PyDict_Check(states_obj)) {
        PyErr_SetString(PyExc_TypeError, "set_block_state: states 必须是 dict，如 {\"facing_direction\": 1}");
        return NULL;
    }

    // 1) 读当前 名称+状态+NBT
    Json::Value root;
    if (!prism_structure_read(x, y, z, 1, 1, 1, timeout_ms, root)) Py_RETURN_FALSE;
    std::string name; Json::Value cur_states, nbt;
    prism_extract_block(root, x, y, z, name, cur_states, nbt);
    if (name.empty()) Py_RETURN_FALSE;   // 空气/读不到，对齐上游「未读取到方块」

    // 2) 合并状态（当前值是扁平字符串，新值带 Python 类型；新值覆盖同键）
    const std::set<std::string>& bool_keys = prism_bool_state_keys();
    std::map<std::string, std::pair<char, std::string>> merged;
    if (cur_states.isObject()) {
        for (const auto& k : cur_states.getMemberNames()) {
            const std::string v = cur_states[k].asString();
            merged[k] = std::make_pair(prism_classify_state(k, v, bool_keys), v);
        }
    }
    PyObject *pk = NULL, *pv = NULL;
    Py_ssize_t posi = 0;
    while (PyDict_Next(states_obj, &posi, &pk, &pv)) {
        const char* ks = PyUnicode_AsUTF8(pk);
        if (!ks) return NULL;
        std::string key(ks);
        if (PyBool_Check(pv)) {
            merged[key] = std::make_pair('b', std::string(pv == Py_True ? "1" : "0"));
        } else if (PyLong_Check(pv)) {
            const long lv = PyLong_AsLong(pv);
            if (PyErr_Occurred()) return NULL;
            // 用户给布尔键传了 0/1 整数 -> 按布尔输出（服务端只认 true/false）
            const char kind = (bool_keys.count(key) && (lv == 0 || lv == 1)) ? 'b' : 'i';
            merged[key] = std::make_pair(kind, std::to_string(lv));
        } else if (PyUnicode_Check(pv)) {
            const char* vs = PyUnicode_AsUTF8(pv);
            if (!vs) return NULL;
            merged[key] = std::make_pair('s', std::string(vs));
        } else {
            PyErr_SetString(PyExc_TypeError,
                "set_block_state: states 的值只能是 str / int / bool");
            return NULL;
        }
    }
    const std::string states_str = prism_build_blockstates(merged);

    // 3) 重放：有实体 NBT 走 NeoPlaceNbtBlock（内部先 setblock 再按类别写 NBT），
    //    普通方块一次 setblock 即可。
    if (nbt.isObject() && !nbt.empty()) {
        Json::StreamWriterBuilder wb;
        wb["indentation"] = "";
        const std::string nbt_json = Json::writeString(wb, nbt);
        char* r = NULL;
        Py_BEGIN_ALLOW_THREADS
        r = NeoPlaceNbtBlock(x, y, z, name.c_str(), states_str.c_str(),
                             nbt_json.c_str(), 0, timeout_ms);
        Py_END_ALLOW_THREADS
        if (!r) Py_RETURN_FALSE;
        bool ok = false;
        Json::Reader jr; Json::Value jroot;
        if (jr.parse(r, jroot) && jroot.isObject()) ok = jroot.get("success", false).asBool();
        FreeMem(r);
        if (!ok) Py_RETURN_FALSE;
    } else {
        CommandRequest req;
        // 去 minecraft: 前缀（与 NeoPlaceNbtBlock / 上游 SetBlock 一致）
        std::string shortName = name;
        if (shortName.rfind("minecraft:", 0) == 0) shortName.erase(0, 10);
        req.command = "setblock " + std::to_string(x) + " " + std::to_string(y) + " "
            + std::to_string(z) + " " + shortName + " " + states_str;
        req.RandomUUID = td_gen_uuid_16();
        if (std::shared_ptr<ConnectInstance> _snap_conn = g_connection_snapshot()) {
            Py_BEGIN_ALLOW_THREADS
            _snap_conn->WritePacket(req);
            Py_END_ALLOW_THREADS
        }
    }
    Py_RETURN_TRUE;
}

// get_block_tile_safe(x, y, z) -> str | None
static PyObject* prism_get_block_tile_safe(PyObject* self, PyObject* args) {
    (void)self;
    long long x, y, z;
    if (!PyArg_ParseTuple(args, "LLL", &x, &y, &z)) return NULL;

    // 机器人名（tp 需要）：基础信息里的键是 neomega 的 BotName
    std::string bot_name;
    char* info = GetClientMaintainedBotBasicInfo();
    if (info) {
        Json::Reader r; Json::Value jroot;
        if (r.parse(info, jroot)) {
            if (jroot.isMember("BotName") && jroot["BotName"].isString())
                bot_name = jroot["BotName"].asString();
            else if (jroot.isMember("name") && jroot["name"].isString())
                bot_name = jroot["name"].asString();
        }
        FreeMem(info);
    }
    // 机器人当前位置（传回用）
    double sx = 0, sy = 0, sz = 0;
    bool has_pos = false;
    char* posj = GetPlayerPos();
    if (posj) {
        Json::Reader r; Json::Value jroot;
        if (r.parse(posj, jroot)) {
            sx = jroot.get("x", 0.0).asDouble();
            sy = jroot.get("y", 0.0).asDouble();
            sz = jroot.get("z", 0.0).asDouble();
            has_pos = true;
        }
        FreeMem(posj);
    }

    // 传送到目标上方高空（tpY=150 与上游一致）加载区块；等一小段再查。
    // 名字/位置拿不到时跳过传送，直接查（退化为 get_block_name 语义）。
    const bool can_tp = !bot_name.empty() && has_pos;
    if (can_tp) {
        std::string cmd = "tp " + bot_name + " " + std::to_string(x) + " 150 " + std::to_string(z);
        SettingsCommand sc; sc.command = cmd; sc.SuppressOutput = true;
        if (std::shared_ptr<ConnectInstance> _snap_conn = g_connection_snapshot()) {
            Py_BEGIN_ALLOW_THREADS
            _snap_conn->WritePacket(sc);
            Py_END_ALLOW_THREADS
        }
        // 等目标坐标的子区块真正到达（事件/轮询混合，不再固定 400ms）。
        {
            Py_BEGIN_ALLOW_THREADS
            SubChunkClient::WaitCachedBlock((int)x, (int)y, (int)z, 0, 400);
            Py_END_ALLOW_THREADS
        }
    }

    // 查询（未命中缓存时会发 SubChunkRequest，最多阻塞 ~1.5s，释放 GIL）
    int32_t rid;
    Py_BEGIN_ALLOW_THREADS
    rid = GetBlockRuntimeIDByBlockPos((int64_t)x, (int64_t)y, (int64_t)z);
    Py_END_ALLOW_THREADS
    char* bname = (rid >= 0) ? GetBlockPosition(rid) : NULL;

    // 传回原位
    if (can_tp) {
        std::string cmd = "tp " + bot_name + " " + std::to_string((long long)sx) + " "
            + std::to_string((long long)sy) + " " + std::to_string((long long)sz);
        SettingsCommand sc; sc.command = cmd; sc.SuppressOutput = true;
        if (std::shared_ptr<ConnectInstance> _snap_conn = g_connection_snapshot()) {
            Py_BEGIN_ALLOW_THREADS
            _snap_conn->WritePacket(sc);
            Py_END_ALLOW_THREADS
        }
    }
    return td_take_pystr_and_free(bname);   // NULL -> None
}

// bot_jump() — 让机器人跳一下
// ⚠ 一律走带锁入口 addInput()：inputData 同时被网络接收线程 push_back（见 CallbackManager），
static PyObject* prism_bot_jump(PyObject* self, PyObject* args) {
    (void)self; (void)args;
    ClientInstance* ci = g_client_instance;
    if (!ci) Py_RETURN_NONE;
    LocalPlayer* lp = ci->getLocalPlayer();
    if (!lp) Py_RETURN_NONE;
    // 幂等：已在表中就不重复添加（addInput 不做去重，故先查快照）。
    // 快照与 addInput 之间是 TOCTOU 窗口，但内容只是「允许重复一个 START_JUMPING」，
    // 服务端对重复输入位是幂等的，因此不需要把两者合并成一次原子的 read-modify-write。
    const std::vector<PlayerAuthInputData> v = lp->snapshotInput();
    if (std::find(v.begin(), v.end(), START_JUMPING) == v.end()) lp->addInput(START_JUMPING);
    Py_RETURN_NONE;
}

// bot_sneak(start) — 开始/停止潜行
// 独有逻辑：操作 LocalPlayer inputData 中的 SNEAKING 标志
static PyObject* prism_bot_sneak(PyObject* self, PyObject* args) {
    int start;
    if (!PyArg_ParseTuple(args, "p", &start)) return NULL;
    ClientInstance* ci = g_client_instance;
    if (!ci) Py_RETURN_NONE;
    LocalPlayer* lp = ci->getLocalPlayer();
    if (!lp) Py_RETURN_NONE;
    if (start) {
        const std::vector<PlayerAuthInputData> v = lp->snapshotInput();
        if (std::find(v.begin(), v.end(), SNEAKING) == v.end()) lp->addInput(SNEAKING);
    } else {
        lp->removeInput(SNEAKING);   // removeInput = erase(remove(...), end)，不在表中时是空操作
    }
    Py_RETURN_NONE;
}

// bot_sprint(start) — 开始/停止疾跑
// 独有逻辑：操作 LocalPlayer inputData 中的 SPRINTING 标志
static PyObject* prism_bot_sprint(PyObject* self, PyObject* args) {
    int start;
    if (!PyArg_ParseTuple(args, "p", &start)) return NULL;
    ClientInstance* ci = g_client_instance;
    if (!ci) Py_RETURN_NONE;
    LocalPlayer* lp = ci->getLocalPlayer();
    if (!lp) Py_RETURN_NONE;
    if (start) {
        const std::vector<PlayerAuthInputData> v = lp->snapshotInput();
        if (std::find(v.begin(), v.end(), SPRINTING) == v.end()) lp->addInput(SPRINTING);
    } else {
        lp->removeInput(SPRINTING);
    }
    Py_RETURN_NONE;
}

// bot_fly(start) — 开始/停止飞行（发送 PlayerAction 包）。
// Action 枚举里飞行对应 **34=start_flying / 35=stop_flying**；18/19 是
// crack_break / change_skin。
static PyObject* prism_bot_fly(PyObject* self, PyObject* args) {
    int start;
    if (!PyArg_ParseTuple(args, "p", &start)) return NULL;
    ClientInstance* ci = g_client_instance;
    if (!ci) Py_RETURN_NONE;
    LocalPlayer* lp = ci->getLocalPlayer();
    if (!lp) Py_RETURN_NONE;
    PlayerAction pa;
    pa.EntityRuntimeID = lp->EntityRuntimeID;
    pa.ActionType = start ? 34 : 35;   // start_flying / stop_flying
    pa.BlockPosition = Vec3d();
    pa.ResultPosition = Vec3d();
    pa.BlockFace = 0;
    std::shared_ptr<ConnectInstance> conn = ci->getInstanceShared();
    if (conn) {
        Py_BEGIN_ALLOW_THREADS
        conn->WritePacket(pa);
        Py_END_ALLOW_THREADS
    }
    Py_RETURN_NONE;
}

// quit(message='', flush_timeout_ms=500) — 优雅离服（模拟完整退出流程）。
//
// （完整说明见 _comment_backup 同名文件）
static PyObject* prism_quit(PyObject* self, PyObject* args) {
    (void)self;
    const char* message = "";
    int flushTimeoutMs = 500;
    if (!PyArg_ParseTuple(args, "|si", &message, &flushTimeoutMs)) return NULL;
    ClientInstance* ci = g_client_instance;
    if (!ci) Py_RETURN_FALSE;
    if (ci->quitGame(message ? message : "", flushTimeoutMs)) Py_RETURN_TRUE;
    Py_RETURN_FALSE;
}

//  方法表

static PyMethodDef prism_methods[] = {
    // 指令与消息
    {"sendcmd_with_resp",    prism_sendcmd_with_resp,    METH_VARARGS, "sendcmd_with_resp(cmd, timeout_ms=5000) -> str|None"},
    {"sendwscmd_with_resp",  prism_sendwscmd_with_resp,  METH_VARARGS, "sendwscmd_with_resp(cmd, timeout_ms=5000) -> str|None（WebSocket 身份）"},
    {"is_cmd_success",       prism_is_cmd_success,       METH_VARARGS, "is_cmd_success(cmd, timeout_ms=5000) -> bool"},
    {"send_chat",            prism_send_chat,            METH_VARARGS, "send_chat(target, message) — 发送聊天消息(tellraw)"},
    {"send_rich_tellraw",    prism_send_rich_tellraw,    METH_VARARGS, "send_rich_tellraw(msg) — 发送原生tellraw富文本"},
    {"send_lines",           prism_send_lines,           METH_VARARGS, "send_lines(player, text, maxLines=50) — 逐行发送长文本"},
    {"player_title",         prism_player_title,         METH_VARARGS, "player_title(target, title, subtitle='') — 显示标题"},
    {"actionbar",            prism_actionbar,            METH_VARARGS, "actionbar(target, bar) — 动作栏消息"},
    // 读取玩家与游戏数据
    {"get_score",            prism_get_score,            METH_VARARGS, "get_score(scb_name, target, timeout_ms=5000) -> int|None"},
    {"get_multi_score",      prism_get_multi_score,      METH_VARARGS, "get_multi_score(target, timeout_ms=5000) -> dict"},
    {"set_score",            prism_set_score,            METH_VARARGS, "set_score(board, target, score) — 写入记分板"},
    {"get_target",           prism_get_target,           METH_VARARGS, "get_target(selector, timeout_ms=5000) -> list[str]"},
    {"get_item",             prism_get_item,             METH_VARARGS, "get_item(target, item_name, specialID=0, timeout_ms=5000) -> int"},
    {"query_player_inventory",prism_query_player_inventory,METH_VARARGS,"query_player_inventory(selector, timeout_ms=5000) -> str"},
    {"get_ticking_area_list",prism_get_ticking_area_list,METH_VARARGS, "get_ticking_area_list(timeout_ms=5000) -> dict"},
    {"get_player_pos",       prism_get_player_pos,       METH_VARARGS, "get_player_pos(target) -> dict{x,y,z,dimension,yaw}|None"},
    // 玩家查询与操作
    {"get_player_name",      prism_get_player_name,      METH_VARARGS, "get_player_name(uuid) -> str|None"},
    {"get_pos_xyz",          prism_get_pos_xyz,          METH_VARARGS, "get_pos_xyz(playername|None) -> (x,y,z)|None"},
    {"player_chat",          prism_player_chat,          METH_VARARGS, "player_chat(playername, msg) — 给指定玩家发聊天"},
    {"player_effect",        prism_player_effect,        METH_VARARGS, "player_effect(playername, effect, duration, level, particles=True)"},
    {"wait_msg",             prism_wait_msg,             METH_VARARGS, "wait_msg(playername|None, timeout_ms=30000) -> str|None"},
    {"chat_offer",           prism_chat_offer,           METH_VARARGS, "chat_offer(playername, msg) -> bool — ConsumeChat 投递"},
    {"player_count",         prism_player_count,        METH_NOARGS,  "player_count() -> int — 在线玩家数量"},
    // 机器人移动控制
    {"rotate",               prism_rotate,               METH_VARARGS, "rotate(pitch, yaw) — 直接设置机器人朝向"},
    {"stop_move",            prism_stop_move,            METH_NOARGS,  "stop_move() — 停止机器人当前移动"},
    {"move_relative",        prism_move_relative,        METH_VARARGS, "move_relative(dx, dy, dz) — 相对当前位置移动（上游 game.move 语义）"},
    // 方块操作
    {"set_block",            prism_set_block,            METH_VARARGS, "set_block(x, y, z, name, states='') — 放置方块"},
    // 方块数据读取（结构快照路径，含 NBT）
    {"get_block_data",       prism_get_block_data,       METH_VARARGS, "get_block_data(x, y, z, timeout_ms=20000) -> dict{name,states,nbt}|None"},
    {"get_block_nbt",        prism_get_block_nbt,        METH_VARARGS, "get_block_nbt(x, y, z, timeout_ms=20000) -> dict（无实体数据返回{}）"},
    {"get_block_state",      prism_get_block_state,      METH_VARARGS, "get_block_state(x, y, z, timeout_ms=20000) -> dict{name,states}|None"},
    {"get_region_block_data",prism_get_region_block_data,METH_VARARGS, "get_region_block_data(x, y, z, sx, sy, sz, timeout_ms=20000) -> dict{'x,y,z':{name,states,nbt}}|None"},
    {"set_block_state",      prism_set_block_state,      METH_VARARGS, "set_block_state(x, y, z, states: dict, timeout_ms=20000) -> bool — 合并写方块状态(保留NBT)"},
    {"get_block_tile_safe",  prism_get_block_tile_safe,  METH_VARARGS, "get_block_tile_safe(x, y, z) -> str|None — 先传送加载区块再查询，查完传回"},
    // 机器人动作
    {"bot_jump",             prism_bot_jump,             METH_NOARGS,  "bot_jump() — 让机器人跳一下"},
    {"bot_sneak",            prism_bot_sneak,            METH_VARARGS, "bot_sneak(start: bool) — 开始/停止潜行"},
    {"bot_sprint",           prism_bot_sprint,           METH_VARARGS, "bot_sprint(start: bool) — 开始/停止疾跑"},
    {"bot_fly",              prism_bot_fly,              METH_VARARGS, "bot_fly(start: bool) — 开始/停止飞行"},
    // 离服
    {"quit",                 prism_quit,                 METH_VARARGS, "quit(message='', flush_timeout_ms=500) -> bool — 优雅离服(发 Disconnect(5)后拆线)"},
    {NULL, NULL, 0, NULL}
};

extern "C" PyMethodDef* get_prism_game_methods(void) { return prism_methods; }
