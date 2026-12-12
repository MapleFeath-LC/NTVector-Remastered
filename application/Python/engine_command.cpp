// engine_command.cpp —— engine 模块的命令流水线接口
// （command_silent / command_silent_guid / command_wait / command_exec /
//   command_exec_origin / command_pending_count），从 engine.cpp 拆出。
//
// 与 engine_query.cpp 的关系：
//   · 本文件只负责「发送 + 按 guid 等 CommandOutput」，不解析具体业务；
//   · 响应分流由 NeoLib 的 NeoWatchCommandGuid/NeoTakeCommandResponseByGuid 承担，
//     全局命令响应队列仍是主通道（prism 的等待逻辑不受影响）。
#include <Python.h>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <string>

#include <json/json.h>

#include "NeoLib.h"
#include "py_tooldelta_shared.h"
#include "engine_internal.h"
#include "engine_module_parts.h"

extern "C" void FreeMem(void* p);

namespace {

// 命令通道要求不带前导 '/'；调用方可以按游戏内写法传。
// 去掉首位 '/' 的实现已收敛到 py_tooldelta_shared.h 的
// td_strip_leading_slash（与 engine_query.cpp 原先那份逐行等价），直接调用即可。

// 16 字节 guid -> 36 字符 uuid（与 CommandRequest.Origin.UUID 的序列化一致）。
std::string guid36_from_bytes(const char* bytes16) {
    char out[37] = {0};
    NeoUuid36FromBytes(reinterpret_cast<const uint8_t*>(bytes16), out);
    return std::string(out);
}

// 发送（automationplayer origin，不回显聊天）并登记按 guid 等待。
void send_silent_and_watch(const std::string& cmd, const std::string& guid36) {
    NeoWatchCommandGuid(guid36.c_str());
    std::string c = cmd;
    Py_BEGIN_ALLOW_THREADS
    SendWebSocketCommandNeedResponse((char*)c.c_str(), (char*)guid36.c_str());
    Py_END_ALLOW_THREADS
}

// 等待某 guid 的 CommandOutput，返回解析后的 dict / None。
PyObject* wait_guid_response(const std::string& guid36, int timeout_ms) {
    // ⚠ 必须在**所有出口**都取消监听。原来 NeoUnwatchCommandGuid 只在超时
    // 分支执行；命中响应时直接 return，监听项永久留在 g_cmdGuidWatch 里。
    // 后果两个：（a）表随每次带 guid 的命令单调增长；
    // （b）g_cmdGuidWatchActive 恒为真，后续普通命令输出永远走 guid 分流路径。
    // 这里用 scope guard，保证任何 return（含解析失败）都会清。
    struct GuidWatchGuard {
        const std::string& guid;
        bool armed = true;
        ~GuidWatchGuard() { if (armed) NeoUnwatchCommandGuid(guid.c_str()); }
    } guard{guid36};

    const auto deadline = std::chrono::steady_clock::now()
        + std::chrono::milliseconds(timeout_ms > 0 ? timeout_ms : 1);
    // 一次等到截止时间：NeoWaitCommandResponseByGuid 内部是条件变量 + 谓词，
    // 响应到达即刻唤醒，没有响应时全程不占 CPU。
    // 原实现按 50ms 切片循环，每次都要「进出 GIL + 加两次锁 + 建一次 std::string key」；
    // 一次 800ms 的等待等于 16 次这样的往返，而它换来的只是「提前 50ms 发现超时」。
    // 断线时也不会更差：连接丢失会同时清空 g_cmdGuidWatch，谓词随即不再成立。
    while (std::chrono::steady_clock::now() < deadline) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now()).count();
        Py_BEGIN_ALLOW_THREADS
        NeoWaitCommandResponseByGuid(guid36.c_str(), (int)(left > 0 ? left : 1));
        Py_END_ALLOW_THREADS

        char* resp = NeoTakeCommandResponseByGuid(guid36.c_str());
        if (!resp) break;      // 已到截止时间（或监听被清），不再空转

        Json::Value root;
        Json::Reader reader;
        const bool ok = reader.parse(resp, root);
        FreeMem(resp);
        if (!ok) Py_RETURN_NONE;
        return EngineJsonToPy(root);
    }
    Py_RETURN_NONE;
}

}  // namespace

// command_silent(cmd) -> bytes（16 字节 guid）
static PyObject* engine_command_silent(PyObject* self, PyObject* args) {
    (void)self;
    const char* cmd;
    if (!PyArg_ParseTuple(args, "s", &cmd)) return NULL;

    const std::string guid16 = td_gen_uuid_16();
    const std::string guid36 = guid36_from_bytes(guid16.data());
    send_silent_and_watch(td_strip_leading_slash(cmd), guid36);
    return PyBytes_FromStringAndSize(guid16.data(), (Py_ssize_t)guid16.size());
}

// command_silent_guid(cmd, guid) -> None（guid 必须是 16 字节）
static PyObject* engine_command_silent_guid(PyObject* self, PyObject* args) {
    (void)self;
    const char* cmd;
    PyObject* guid_obj;
    if (!PyArg_ParseTuple(args, "sO", &cmd, &guid_obj)) return NULL;
    if (!PyBytes_Check(guid_obj) || PyBytes_GET_SIZE(guid_obj) != 16) {
        PyErr_SetString(PyExc_ValueError, "guid must be 16 bytes");
        return NULL;
    }
    send_silent_and_watch(td_strip_leading_slash(cmd), guid36_from_bytes(PyBytes_AS_STRING(guid_obj)));
    Py_RETURN_NONE;
}

// command_wait(guid, timeout_ms=5000) -> dict|None
static PyObject* engine_command_wait(PyObject* self, PyObject* args) {
    (void)self;
    PyObject* guid_obj;
    int timeout_ms = 5000;
    if (!PyArg_ParseTuple(args, "O|i", &guid_obj, &timeout_ms)) return NULL;
    if (!PyBytes_Check(guid_obj) || PyBytes_GET_SIZE(guid_obj) != 16) {
        PyErr_SetString(PyExc_ValueError, "guid must be 16 bytes");
        return NULL;
    }
    return wait_guid_response(guid36_from_bytes(PyBytes_AS_STRING(guid_obj)), timeout_ms);
}

// command_exec(cmd, timeout_ms=5000) -> dict|None
static PyObject* engine_command_exec(PyObject* self, PyObject* args) {
    (void)self;
    const char* cmd;
    int timeout_ms = 5000;
    if (!PyArg_ParseTuple(args, "s|i", &cmd, &timeout_ms)) return NULL;

    const std::string guid16 = td_gen_uuid_16();
    const std::string guid36 = guid36_from_bytes(guid16.data());
    send_silent_and_watch(td_strip_leading_slash(cmd), guid36);
    return wait_guid_response(guid36, timeout_ms);
}

// command_exec_origin(cmd, guid, timeout_ms=5000) -> dict|None
// 与 command_exec 相同，但使用调用方给的 16 字节 origin guid。
static PyObject* engine_command_exec_origin(PyObject* self, PyObject* args) {
    (void)self;
    const char* cmd;
    PyObject* guid_obj;
    int timeout_ms = 5000;
    if (!PyArg_ParseTuple(args, "sO|i", &cmd, &guid_obj, &timeout_ms)) return NULL;
    if (!PyBytes_Check(guid_obj) || PyBytes_GET_SIZE(guid_obj) != 16) {
        PyErr_SetString(PyExc_ValueError, "guid must be 16 bytes");
        return NULL;
    }
    const std::string guid36 = guid36_from_bytes(PyBytes_AS_STRING(guid_obj));
    send_silent_and_watch(td_strip_leading_slash(cmd), guid36);
    return wait_guid_response(guid36, timeout_ms);
}

// command_pending_count() -> int（仍在等输出的命令数）
static PyObject* engine_command_pending_count(PyObject* self, PyObject* args) {
    (void)self; (void)args;
    return PyLong_FromLong(NeoCommandGuidWatchCount());
}

static PyMethodDef kCommandMethods[] = {
    {"command_silent", engine_command_silent, METH_VARARGS,
     "Send a silent command with automationplayer origin (no chat echo). Returns 16-byte guid."},
    {"command_silent_guid", engine_command_silent_guid, METH_VARARGS,
     "Send a silent command with an explicit 16-byte guid."},
    {"command_wait", engine_command_wait, METH_VARARGS,
     "Wait for the CommandOutput of a guid. Returns dict or None on timeout."},
    {"command_exec", engine_command_exec, METH_VARARGS,
     "Send a silent command and wait for its output. Returns dict."},
    {"command_exec_origin", engine_command_exec_origin, METH_VARARGS,
     "Send a command with an explicit origin guid and wait for its output. Returns dict."},
    {"command_pending_count", engine_command_pending_count, METH_NOARGS,
     "Number of commands waiting for output."},
    {NULL, NULL, 0, NULL}
};

int EngineRegisterCommandMethods(PyObject* module) {
    return EngineAddMethods(module, kCommandMethods);
}
