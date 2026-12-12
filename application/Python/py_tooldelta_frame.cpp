//  py_tooldelta_frame.cpp —— ToolDelta frame.py 对齐层。
//  只放上游真实存在的 API（sendaicmd*/sendpacket/notify_to_server/subtitle）。
#define _HAS_STD_BYTE 0
#include <Python.h>
#include <string>
#include <vector>
#include <stdint.h>
#include <chrono>
#include <cstddef>
#include <string.h>

#include "py_tooldelta_shared.h"
#include "py_tooldelta_ai_resp.h"
#include "MsgPackCompat.h"   // MpValue / MpWriter / mp_pack（umsgpack compatibility=True 口径）
#include "PacketBase.h"
#include "PyRpc.h"
#include "SettingsCommand.h"
#include "ClientInstance.h"
#include "NeoLib.h"
#include "Logger.h"
#include "json/json.h"

extern "C" void FreeMem(void* p);

// ---- MsgPack ----
// 复用 Core/MsgPackCompat.h 的编码器，而不是本地手写：该口径与部署侧
// umsgpack(compatibility=True) 逐字节一致 —— 32..65535 字节的字符串写 raw16(0xDA)，
// 绝不写 str8(0xD9)（服务端旧解析器不认 str8，长命令会被判坏包踢线）。
// 另：原实现 write_u32_le 把 raw32/array32 头写成小端，同样偏离真身。

// 打包 ModEvent 外层：["ModEventC2S", [gameNs, modNs, eventName, data], nil]
// ⚠ 事件数据必须是**对象**（上游协议按 map 取值）：旧实现固定发
// [arg1, arg2, arg3] 三元数组，服务端取 cmd 必然落空，命令被静默丢弃。
static std::string build_modevent_msgpack(const std::string& gameNs, const std::string& modNs,
                                          const std::string& eventName, const MpValue& data) {
    MpValue root = MpValue::make_array();
    root.push(MpValue::make_str("ModEventC2S"));
    MpValue inner = MpValue::make_array();
    inner.push(MpValue::make_str(gameNs));
    inner.push(MpValue::make_str(modNs));
    inner.push(MpValue::make_str(eventName));
    inner.push(data);
    root.push(inner);
    root.push(MpValue::make_nil());
    return mp_pack(root);
}

// Python 对象 -> MpValue（None/bool/int/float/str/bytes/bytearray/list/tuple/dict）。
// depth：容器可自引用（lst.append(lst)），无上限会打爆 C 栈。
static bool py_to_mpvalue(PyObject* o, MpValue& out, uint32_t depth) {
    static const uint32_t kMaxDepth = 64;
    if (depth > kMaxDepth) {
        PyErr_SetString(PyExc_RecursionError, "eventData 嵌套层数超过 64");
        return false;
    }
    if (o == Py_None) { out = MpValue::make_nil(); return true; }
    if (PyBool_Check(o)) { out = MpValue::make_bool(o == Py_True); return true; }   // 必须先于 PyLong_Check
    if (PyLong_Check(o)) {
        long long v = PyLong_AsLongLong(o);
        if (v == -1 && PyErr_Occurred()) return false;   // OverflowError 已置位
        out = MpValue::make_int((int64_t)v);
        return true;
    }
    if (PyFloat_Check(o)) { out = MpValue::make_double(PyFloat_AsDouble(o)); return true; }
    if (PyUnicode_Check(o)) {
        Py_ssize_t n = 0;
        const char* s = PyUnicode_AsUTF8AndSize(o, &n);
        if (!s) return false;
        out = MpValue::make_str(std::string(s, (size_t)n));
        return true;
    }
    if (PyBytes_Check(o)) {
        out = MpValue::make_bin(std::string(PyBytes_AS_STRING(o), (size_t)PyBytes_GET_SIZE(o)));
        return true;
    }
    if (PyByteArray_Check(o)) {
        out = MpValue::make_bin(std::string(PyByteArray_AS_STRING(o), (size_t)PyByteArray_GET_SIZE(o)));
        return true;
    }
    if (PyList_Check(o) || PyTuple_Check(o)) {
        PyObject* seq = PySequence_Fast(o, "eventData 需要可迭代序列");
        if (!seq) return false;
        const size_t n = (size_t)PySequence_Fast_GET_SIZE(seq);
        MpValue arr = MpValue::make_array();
        arr.arr.reserve(n < 1024 ? n : 1024);
        for (size_t i = 0; i < n; i++) {
            MpValue item;
            if (!py_to_mpvalue(PySequence_Fast_GET_ITEM(seq, (Py_ssize_t)i), item, depth + 1)) {
                Py_DECREF(seq);
                return false;
            }
            arr.push(item);
        }
        Py_DECREF(seq);
        out = arr;
        return true;
    }
    if (PyDict_Check(o)) {
        MpValue m = MpValue::make_map();
        PyObject* key = NULL; PyObject* val = NULL;
        Py_ssize_t pos = 0;
        while (PyDict_Next(o, &pos, &key, &val)) {   // Py3.7+ 插入序，与 umsgpack 保序一致
            MpValue k, v;
            if (!py_to_mpvalue(key, k, depth + 1)) return false;
            if (!py_to_mpvalue(val, v, depth + 1)) return false;
            m.map.push_back(std::make_pair(k, v));
        }
        out = m;
        return true;
    }
    PyErr_Format(PyExc_TypeError, "eventData 不支持的类型: %s", Py_TYPE(o)->tp_name);
    return false;
}

// 投递一个已构造好的包。释放 GIL：WritePacket 可能因高水位背压等待，
// 持 GIL 会连带冻结所有 Python 线程（含事件回调）。
#define TD_WRITE_PACKET(pkt)                                              \
    if (std::shared_ptr<ConnectInstance> _snap_conn = g_connection_snapshot()) { \
        Py_BEGIN_ALLOW_THREADS                                            \
        _snap_conn->WritePacket(pkt);                                     \
        Py_END_ALLOW_THREADS                                              \
    }

// ---- AI 命令通道（frame.py GameCtrl.sendaicmd / sendaicmd_with_resp）----

// 取 bot 的实体 runtime id（服务端靠 playerId 把魔法命令关联到玩家）。
// ⚠ neomega 字段名是 BotRuntimeID（见 NeoLib::GetClientMaintainedBotBasicInfo 与
//   CallbackManager 的兜底 JSON）。旧实现按 "runtimeID" 取值，而该键不存在，
//   结果 playerId 恒为空串 —— 服务端关联不到玩家，指令被丢弃且一条回包都没有。
static std::string bot_runtime_id_str() {
    // ★ 缓存 ★ 每条 aicmd 都要这个 playerId，而 GetClientMaintainedBotBasicInfo()
    // 会现场拼一份 JSON、这里再用 Json::Reader 解析回来 —— 一次导入要发上百条
    // aicmd（replaceitem / enchant / fill …），那就是上百次「拼 JSON + 解析 JSON」。
    // 用「本地玩家 runtime id」当缓存键：换服/重连后 id 必变，缓存自然失效。
    static int32_t  cachedForRid = 0;
    static std::string cachedRid;
    const int32_t ridNow = GetClientRuntimeID();
    if (cachedForRid != 0 && cachedForRid == ridNow && !cachedRid.empty()) {
        return cachedRid;
    }
    std::string out;
    char* botInfo = GetClientMaintainedBotBasicInfo();
    if (botInfo) {
        Json::Reader r; Json::Value root;
        if (r.parse(botInfo, root)) {
            static const char* kKeys[] = {"BotRuntimeID", "runtimeID", "runtime_id"};
            for (int i = 0; i < 3; i++) {
                if (!root.isMember(kKeys[i])) continue;
                Json::Value rid = root[kKeys[i]];
                out = rid.isIntegral() ? std::to_string(rid.asInt64()) : rid.asString();
                break;
            }
        }
        FreeMem(botInfo);
    }
    if (out.empty() || out == "0") {
        // 兜底：本地玩家（= bot）的实体 runtime id，两处数据源同源。
        if (ridNow > 0) out = std::to_string(ridNow);
    }
    if (!out.empty() && out != "0" && ridNow > 0) {
        cachedForRid = ridNow;
        cachedRid = out;
    }
    return out;
}

// 发送一条 AI 命令，返回本次请求使用的 uuid（sendaicmd_with_resp 需要它来配对响应）。
static std::string send_ai_command_raw(const char* cmd) {
    const std::string bot_rid_str = bot_runtime_id_str();
    if (bot_rid_str.empty()) {
        static bool warned = false;
        if (!warned) {
            warned = true;
            LOG(LOG_WARN, "[tooldelta] sendaicmd: 取不到 BotRuntimeID，playerId 为空，服务端可能不回包");
        }
    }
    const std::string new_uuid = td_gen_uuid_36();
    // 与 ToolDelta frame.py::sendaicmdonly 一致：
    //   {"playerId": <runtimeID>, "cmd": <cmd>, "uuid": <uuid4>}
    // 键顺序也照抄（map 保序，便于与上游逐字节对照）。
    MpValue data = MpValue::make_map();
    data.set(MpValue::make_str("playerId"), MpValue::make_str(bot_rid_str));
    data.set(MpValue::make_str("cmd"), MpValue::make_str(std::string(cmd)));
    data.set(MpValue::make_str("uuid"), MpValue::make_str(new_uuid));
    PyRpc rpc;
    rpc.rpcdata = build_modevent_msgpack("Minecraft", "aiCommand", "ExecuteCommandEvent", data);
    TD_WRITE_PACKET(rpc)
    return new_uuid;
}

// ---- aicmd 批量：N 条命令拼成一组 RakNet 帧，一次 WriteFramedBatch 投递 ----

// 拼一条 aicmd 的 PyRpc 帧：varint(200) + varint(payloadLen) + varint(blobLen) + blob + clientID
// outUuid 非空时回填本次请求的 uuid（批量等待回执要用它配对）。
static void append_ai_cmd_frame(std::vector<uint8_t>& out, const std::string& bot_rid,
                                const char* cmd, size_t cmdLen,
                                std::string* outUuid = nullptr) {
    MpValue data = MpValue::make_map();
    data.set(MpValue::make_str("playerId"), MpValue::make_str(bot_rid));
    data.set(MpValue::make_str("cmd"), MpValue::make_str(std::string(cmd, cmdLen)));
    const std::string uuid = td_gen_uuid_36();
    data.set(MpValue::make_str("uuid"), MpValue::make_str(uuid));
    if (outUuid) *outUuid = uuid;
    const std::string blob =
        build_modevent_msgpack("Minecraft", "aiCommand", "ExecuteCommandEvent", data);
    unsigned char idBuf[5] = { 0 };
    const size_t idLen = BinaryWriter::uint_to_varint((uint64_t)IDPyRpc, idBuf);
    const size_t blobLen = blob.size();
    const size_t payloadLen = idLen + BinaryWriter::calculateVarintSizeFast((int32_t)blobLen)
                              + blobLen + 4;
    const size_t need = BinaryWriter::calculateVarintSizeFast((int32_t)payloadLen) + payloadLen;
    const size_t base = out.size();
    out.resize(base + need);
    uint8_t* p = out.data() + base;
    p += BinaryWriter::uint_to_varint((uint64_t)payloadLen, p);
    memcpy(p, idBuf, idLen);
    p += idLen;
    p += BinaryWriter::uint_to_varint((uint64_t)blobLen, p);
    if (blobLen) { memcpy(p, blob.data(), blobLen); p += blobLen; }
    const uint32_t cid = (uint32_t)PyRpcClientID;
    p[0] = (uint8_t)(cid & 0xFF); p[1] = (uint8_t)((cid >> 8) & 0xFF);
    p[2] = (uint8_t)((cid >> 16) & 0xFF); p[3] = (uint8_t)((cid >> 24) & 0xFF);
}

// sendaicmd_batch(list[str]) -> int（实际投递条数，不是传入条数）
// 每条 aicmd 原本一个独立 PyRpc 包；这里攒成一组帧，一次投递，省掉每条一次跨语言调用、
// 一次 msgpack 打包、一次独立加锁。契约与 settingscommand_batch 对齐。
static PyObject* td_sendaicmd_batch(PyObject* self, PyObject* args) {
    (void)self;
    PyObject* seq = NULL;
    if (!PyArg_ParseTuple(args, "O", &seq)) return NULL;
    if (!PyList_Check(seq)) {
        PyErr_SetString(PyExc_TypeError, "sendaicmd_batch(list[str]) 需要一个字符串列表");
        return NULL;
    }
    const Py_ssize_t total = PyList_GET_SIZE(seq);
    if (total <= 0) return PyLong_FromLong(0);
    if (total > 100000) {
        PyErr_SetString(PyExc_ValueError, "sendaicmd_batch: 单批条数超过 100000");
        return NULL;
    }
    std::shared_ptr<ConnectInstance> inst = g_connection_snapshot();
    if (!inst) {
        PyErr_SetString(PyExc_RuntimeError, "sendaicmd_batch: 连接未就绪");
        return NULL;
    }
    std::vector<const char*> cmdPtr;
    std::vector<Py_ssize_t> cmdLens;
    cmdPtr.reserve((size_t)total);
    cmdLens.reserve((size_t)total);
    for (Py_ssize_t i = 0; i < total; i++) {
        PyObject* item = PyList_GET_ITEM(seq, i);
        if (!PyUnicode_Check(item)) {
            PyErr_SetString(PyExc_TypeError, "sendaicmd_batch: 列表元素必须是 str");
            return NULL;
        }
        Py_ssize_t len = 0;
        const char* s = PyUnicode_AsUTF8AndSize(item, &len);
        if (!s) return NULL;
        cmdPtr.push_back(s);
        cmdLens.push_back(len);
    }
    const std::string bot_rid = bot_runtime_id_str();
    if (bot_rid.empty()) {
        static bool warned = false;
        if (!warned) {
            warned = true;
            LOG(LOG_WARN, "[tooldelta] sendaicmd_batch: 取不到 BotRuntimeID，playerId 为空，服务端可能不回包");
        }
    }
    static const size_t kFlushBytes = 256 * 1024;
    int sent = 0;
    bool aborted = false;
    std::vector<uint8_t> frames;
    frames.reserve(kFlushBytes + 4096);
    uint32_t pending = 0;
    Py_BEGIN_ALLOW_THREADS
    try {
        for (Py_ssize_t i = 0; i < total; i++) {
            append_ai_cmd_frame(frames, bot_rid, cmdPtr[(size_t)i], (size_t)cmdLens[(size_t)i]);
            ++pending;
            if (frames.size() >= kFlushBytes) {
                if (inst->WriteFramedBatch(frames.data(), frames.size(), pending) != 0) {
                    aborted = true;
                    break;
                }
                sent += (int)pending;
                frames.clear();
                pending = 0;
            }
        }
        if (!aborted && pending > 0) {
            if (inst->WriteFramedBatch(frames.data(), frames.size(), pending) == 0) sent += (int)pending;
        }
    } catch (...) {
        aborted = true;
    }
    Py_END_ALLOW_THREADS
    if (aborted && sent == 0) {
        PyErr_SetString(PyExc_RuntimeError, "sendaicmd_batch: 投递被拒（背压或已断开）");
        return NULL;
    }
    return PyLong_FromLong((long)sent);
}

// ── 命令通道重定向的实现（声明见 py_tooldelta_shared.h）──────────────────────────
// SettingsCommand(140) 在联机服上只本地执行、CommandRequest(77) 受 512 字节上限，
// 两者都不保证服务端真的执行；aiCommand 通道是唯一被实测证明能落到服务端的。
// 这三个函数把 engine.settingscommand / command / settingscommand_batch 统一改走它，
// 失败（无连接、拿不到 bot runtime id、投递被拒）时返回 false/0 让调用方回退原通道。

bool td_ai_cmd_route_ready() {
    if (!g_connection_snapshot()) return false;
    return !bot_runtime_id_str().empty();
}

bool td_ai_cmd_route(const std::string& cmd, const char* uuidOrNull) {
    std::shared_ptr<ConnectInstance> inst = g_connection_snapshot();
    if (!inst) return false;
    const std::string bot_rid = bot_runtime_id_str();
    if (bot_rid.empty()) return false;
    std::string body = td_strip_leading_slash(cmd.c_str());
    if (body.empty()) return false;
    MpValue data = MpValue::make_map();
    data.set(MpValue::make_str("playerId"), MpValue::make_str(bot_rid));
    data.set(MpValue::make_str("cmd"), MpValue::make_str(body));
    const std::string uuid = (uuidOrNull && *uuidOrNull) ? std::string(uuidOrNull)
                                                         : td_gen_uuid_36();
    data.set(MpValue::make_str("uuid"), MpValue::make_str(uuid));
    PyRpc rpc;
    rpc.rpcdata = build_modevent_msgpack("Minecraft", "aiCommand", "ExecuteCommandEvent", data);
    int rc = 0;
    Py_BEGIN_ALLOW_THREADS
    rc = inst->WritePacket(rpc);
    Py_END_ALLOW_THREADS
    return rc == 0;
}

int td_ai_cmd_route_batch(const std::vector<std::string>& cmds) {
    if (cmds.empty()) return 0;
    std::shared_ptr<ConnectInstance> inst = g_connection_snapshot();
    if (!inst) return 0;
    const std::string bot_rid = bot_runtime_id_str();
    if (bot_rid.empty()) return 0;
    static const size_t kFlushBytes = 256 * 1024;
    int sent = 0;
    bool aborted = false;
    std::vector<uint8_t> frames;
    frames.reserve(kFlushBytes + 4096);
    uint32_t pending = 0;
    Py_BEGIN_ALLOW_THREADS
    try {
        for (size_t i = 0; i < cmds.size(); i++) {
            const std::string body = td_strip_leading_slash(cmds[i].c_str());
            if (body.empty()) continue;
            append_ai_cmd_frame(frames, bot_rid, body.c_str(), body.size());
            ++pending;
            if (frames.size() >= kFlushBytes) {
                if (inst->WriteFramedBatch(frames.data(), frames.size(), pending) != 0) {
                    aborted = true;
                    break;
                }
                sent += (int)pending;
                frames.clear();
                pending = 0;
            }
        }
        if (!aborted && pending > 0) {
            if (inst->WriteFramedBatch(frames.data(), frames.size(), pending) == 0) {
                sent += (int)pending;
            }
        }
    } catch (...) {
        aborted = true;
    }
    Py_END_ALLOW_THREADS
    if (aborted && sent == 0) return 0;
    return sent;
}
// sendaicmd_with_resp_batch(list[str], timeout_ms=5000) -> list[dict{msg,success}|None]
//
// 与 sendaicmd_with_resp 同口径，但 N 条命令一次投递、一组回执等齐：同一件的 2 条 /enchant
// 各等各的回包就是 2 个 RTT；同时发出去服务端在同一 tick 顺序执行并回两条，只吃 1 个 RTT
// （27 件省 27 个 RTT，实测 ~0.04s/件 ⇒ ~1.1s）。
// 保证：命令顺序与通道不变（仍走 aiCommand 的 ExecuteCommandEvent），只是不再逐条阻塞；
//   每条独立 uuid、按 uuid 配对不串条；任一条超时只让它自己返回 None（deadline 共用）。
static PyObject* td_sendaicmd_with_resp_batch(PyObject* self, PyObject* args) {
    (void)self;
    PyObject* seq = NULL;
    int timeout_ms = 5000;
    if (!PyArg_ParseTuple(args, "O|i", &seq, &timeout_ms)) return NULL;
    if (!PyList_Check(seq)) {
        PyErr_SetString(PyExc_TypeError, "sendaicmd_with_resp_batch(list[str], timeout_ms=5000)");
        return NULL;
    }
    const Py_ssize_t total = PyList_GET_SIZE(seq);
    if (total <= 0) return PyList_New(0);
    if (total > 256) {
        PyErr_SetString(PyExc_ValueError, "sendaicmd_with_resp_batch: 单批超过 256 条");
        return NULL;
    }
    std::vector<const char*> cmdPtr;
    std::vector<Py_ssize_t> cmdLens;
    cmdPtr.reserve((size_t)total);
    cmdLens.reserve((size_t)total);
    for (Py_ssize_t i = 0; i < total; i++) {
        PyObject* item = PyList_GET_ITEM(seq, i);
        if (!PyUnicode_Check(item)) {
            PyErr_SetString(PyExc_TypeError, "sendaicmd_with_resp_batch: 列表元素必须是 str");
            return NULL;
        }
        Py_ssize_t len = 0;
        const char* s = PyUnicode_AsUTF8AndSize(item, &len);
        if (!s) return NULL;
        cmdPtr.push_back(s);
        cmdLens.push_back(len);
    }
    std::shared_ptr<ConnectInstance> inst = g_connection_snapshot();
    if (!inst) {
        PyErr_SetString(PyExc_RuntimeError, "sendaicmd_with_resp_batch: 连接未就绪");
        return NULL;
    }
    const std::string bot_rid = bot_runtime_id_str();

    std::vector<std::string> uuids;
    uuids.reserve((size_t)total);
    std::vector<uint8_t> frames;
    frames.reserve(4096 * (size_t)total);
    bool sendFailed = false;
    Py_BEGIN_ALLOW_THREADS
    try {
        for (Py_ssize_t i = 0; i < total; i++) {
            std::string u;
            append_ai_cmd_frame(frames, bot_rid, cmdPtr[(size_t)i], (size_t)cmdLens[(size_t)i], &u);
            uuids.push_back(std::move(u));
        }
        if (inst->WriteFramedBatch(frames.data(), frames.size(), (uint32_t)total) != 0) sendFailed = true;
    } catch (...) {
        sendFailed = true;
    }
    Py_END_ALLOW_THREADS
    if (sendFailed) {
        PyErr_SetString(PyExc_RuntimeError, "sendaicmd_with_resp_batch: 投递被拒（背压或已断开）");
        return NULL;
    }

    PyObject* outList = PyList_New(total);
    if (!outList) return NULL;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    for (Py_ssize_t i = 0; i < total; i++) {
        std::string output;
        bool has_result = false, success = false, got_last = false;
        while (std::chrono::steady_clock::now() < deadline) {
            AIRespEntry e;
            int rc;
            Py_BEGIN_ALLOW_THREADS
                rc = AICommandResponseQueue::instance().wait_pop_until(uuids[(size_t)i], e, deadline);
            Py_END_ALLOW_THREADS
            if (rc != 1) break;
            if (!e.msg.empty()) { if (!output.empty()) output += "\n"; output += e.msg; }
            if (e.is_last) got_last = true;
            if (e.has_result) { has_result = true; success = e.success; }
            if (has_result || got_last) break;
        }
        AICommandResponseQueue::instance().clear(uuids[(size_t)i]);
        PyObject* item = NULL;
        if (!has_result && !got_last && output.empty()) {
            item = Py_None;
            Py_INCREF(item);
        } else {
            const bool ok = has_result ? success : (got_last || !output.empty());
            item = PyDict_New();
            if (item) {
                PyObject* v = PyUnicode_FromString(output.c_str());
                if (v) { PyDict_SetItemString(item, "msg", v); Py_DECREF(v); }
                PyObject* b = PyBool_FromLong(ok ? 1L : 0L);
                if (b) { PyDict_SetItemString(item, "success", b); Py_DECREF(b); }
            }
        }
        if (!item) { Py_DECREF(outList); return NULL; }
        PyList_SET_ITEM(outList, i, item);   // 窃取引用
    }
    return outList;
}

// sendaicmd(cmd) -> None
static PyObject* td_sendaicmd(PyObject* self, PyObject* args) {
    (void)self;
    const char* cmd;
    if (!PyArg_ParseTuple(args, "s", &cmd)) return NULL;
    send_ai_command_raw(cmd);
    Py_RETURN_NONE;
}

// sendaicmd_with_resp(cmd, timeout_ms=5000) -> dict{msg,success}|None
// 响应路径：onPyRpc -> try_parse_ai_response -> AICommandResponseQueue::push
//   -> cv_.notify_all() 唤醒 wait_pop_until（条件变量，不是轮询）。
// 结束条件：收到 AfterExecuteCommandEvent（判定权威结果），或收到 is_last=true
// 的末条输出；两者都没有则等到超时。全程无响应时返回 None。
static PyObject* td_sendaicmd_with_resp(PyObject* self, PyObject* args) {
    (void)self;
    const char* cmd; int timeout_ms = 5000;
    if (!PyArg_ParseTuple(args, "s|i", &cmd, &timeout_ms)) return NULL;
    std::string uuid = send_ai_command_raw(cmd);
    std::string output;
    bool has_result = false, success = false, got_last = false;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        AIRespEntry e;
        int rc;
        Py_BEGIN_ALLOW_THREADS
            rc = AICommandResponseQueue::instance().wait_pop_until(uuid, e, deadline);
        Py_END_ALLOW_THREADS
        if (rc != 1) break;   // rc == 0 超时
        if (!e.msg.empty()) { if (!output.empty()) output += "\n"; output += e.msg; }
        if (e.is_last) got_last = true;
        if (e.has_result) { has_result = true; success = e.success; }
        if (has_result || got_last) break;
    }
    AICommandResponseQueue::instance().clear(uuid);
    if (!has_result && !got_last && output.empty()) Py_RETURN_NONE;
    // 没收到 After 事件时由输出推断：ExecuteCommandOutputEvent 只在魔法命令
    // 成功时下发（见 Go 侧 execute_command_output_event.go 的头注释）。
    const bool ok = has_result ? success : (got_last || !output.empty());
    PyObject* d = PyDict_New();
    if (!d) return NULL;
    {   // PyDict_SetItemString 不窃取 value 引用
        PyObject* v = PyUnicode_FromString(output.c_str());
        if (v) { PyDict_SetItemString(d, "msg", v); Py_DECREF(v); }
    }
    {
        PyObject* v = PyBool_FromLong(ok ? 1L : 0L);
        if (v) { PyDict_SetItemString(d, "success", v); Py_DECREF(v); }
    }
    return d;
}

// ---- 服务器通知 / 原始包（game_utils notifyToServer / sendPacket）----

// notify_to_server(gameNs, modNs, eventName, eventData=None) -> None
// 与上游 game_utils.notifyToServer 一致：事件数据是第 4 个槽位的**任意对象**，
// 由插件直接传 dict/list/str/...（旧实现只收 JSON 字符串且塞进字符串数组，
// 服务端按 map 取字段必然取空）。
static PyObject* td_notify_to_server(PyObject* self, PyObject* args) {
    (void)self;
    const char* gameNs; const char* modNs; const char* eventName;
    PyObject* data = Py_None;
    if (!PyArg_ParseTuple(args, "sss|O", &gameNs, &modNs, &eventName, &data)) return NULL;
    MpValue v;
    if (!py_to_mpvalue(data, v, 0)) return NULL;
    PyRpc rpc;
    rpc.rpcdata = build_modevent_msgpack(gameNs, modNs, eventName, v);
    TD_WRITE_PACKET(rpc)
    Py_RETURN_NONE;
}

// sendpacket(pid, payload) -> None
// payload 接受 bytes / bytearray / str：上游 game_ctrl.sendPacket 直接收 bytes，
// 旧实现只收 str 且逐字符丢弃 NUL，二进制负载无法发送。
static PyObject* td_sendpacket(PyObject* self, PyObject* args) {
    (void)self;
    int pid; PyObject* payload;
    if (!PyArg_ParseTuple(args, "iO", &pid, &payload)) return NULL;
    std::vector<uint8_t> data;
    // 包 ID 是 varuint（LEB128），不是单字节：ID >= 128 时单字节会把续位泄漏到负载里。
    uint32_t id = (uint32_t)pid;
    do {
        uint8_t b = (uint8_t)(id & 0x7F);
        id >>= 7;
        if (id) b |= 0x80;
        data.push_back(b);
    } while (id);
    if (PyUnicode_Check(payload)) {
        const char* s = PyUnicode_AsUTF8(payload);
        if (!s) return NULL;
        for (const char* p = s; *p; p++) data.push_back((uint8_t)*p);
    } else if (PyBytes_Check(payload)) {
        Py_ssize_t n = PyBytes_GET_SIZE(payload);
        const unsigned char* p = (const unsigned char*)PyBytes_AS_STRING(payload);
        data.insert(data.end(), p, p + n);
    } else if (PyByteArray_Check(payload)) {
        Py_ssize_t n = PyByteArray_GET_SIZE(payload);
        const unsigned char* p = (const unsigned char*)PyByteArray_AS_STRING(payload);
        data.insert(data.end(), p, p + n);
    } else {
        PyErr_SetString(PyExc_TypeError, "sendpacket 的 payload 必须是 bytes/bytearray/str");
        return NULL;
    }
    TD_WRITE_PACKET(data)
    Py_RETURN_NONE;
}

// ---- 字幕（frame.py player_subtitle）----

// subtitle(target, subtitle) -> None
static PyObject* td_subtitle(PyObject* self, PyObject* args) {
    (void)self;
    const char* target; const char* subtitle;
    if (!PyArg_ParseTuple(args, "ss", &target, &subtitle)) return NULL;
    SettingsCommand sc;
    sc.command = "titleraw " + td_player_selector(target) + " subtitle {\"rawtext\":[{\"text\":\""
                 + td_escape_json_str(subtitle) + "\"}]}";
    sc.SuppressOutput = true;
    TD_WRITE_PACKET(sc)
    Py_RETURN_NONE;
}

static PyMethodDef td_frame_methods[] = {
    {"sendaicmdonly",       td_sendaicmd,           METH_VARARGS, "sendaicmdonly(cmd) -> None（仅发送，不等待回包）"},
    {"sendaicmd_with_resp", td_sendaicmd_with_resp, METH_VARARGS, "sendaicmd_with_resp(cmd, timeout_ms=5000) -> dict{msg,success}|None"},
    {"sendaicmd_batch",    td_sendaicmd_batch,     METH_VARARGS, "sendaicmd_batch(list[str]) -> int（实际投递条数）"},
    {"sendaicmd_with_resp_batch", td_sendaicmd_with_resp_batch, METH_VARARGS,
     "sendaicmd_with_resp_batch(list[str], timeout_ms=5000) -> list[dict{msg,success}|None]（一次投递、等齐回执）"},
    {"notify_to_server",    td_notify_to_server,    METH_VARARGS, "notify_to_server(gameNs, modNs, eventName, eventData=None) -> None"},
    {"sendpacket",          td_sendpacket,          METH_VARARGS, "sendpacket(pid, payload) -> None"},
    {"subtitle",            td_subtitle,            METH_VARARGS, "subtitle(target, subtitle) -> None"},
    {NULL, NULL, 0, NULL}
};

extern "C" PyMethodDef* get_td_frame_methods(void) { return td_frame_methods; }
