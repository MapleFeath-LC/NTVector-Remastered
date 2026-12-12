#include "McpRpcHandler.h"

#include <Python.h>

#include <string>
#include <vector>

#include "ConnectInstance.h"
#include "Logger.h"
#include "McpRpcLogic.h"       // Core/ 同目录：分派、反作弊链与 msgpack 构造（纯逻辑）
#include "RpcSend.h"           // 与 GameStartup 共用的 PyRpc 发送
#include "StartupParams.h"
#include "WindowsEncodingConverter.h"
#include "engine_wrapper.h"
// EasyUtils 的真身在 Crypto/：根下只有 EasyUtils.h 的转发 shim。
// 与 Core/LoginAuth.h、Core/CallbackManager.h 的既有做法一致。
#include "Crypto/EasyUtils.h"

namespace {

using McpRpcLogic::RpcAction;
using McpRpcLogic::ValueBytes;

// MpValue -> Python 对象（仅 "c" 命令透传 uid2id 载荷时需要）。调用前必须已持有 GIL。
PyObject* ValueToPy(const MpValue& v) {
    switch (v.type) {
        case MpValue::NIL:
            Py_INCREF(Py_None);
            return Py_None;
        case MpValue::BOOL:
            return PyBool_FromLong(v.b ? 1 : 0);
        case MpValue::INT:
            return PyLong_FromLongLong((long long)v.i);
        case MpValue::DOUBLE:
            return PyFloat_FromDouble(v.d);
        case MpValue::STR:
            // 读侧已校验过 UTF-8；仍走项目统一入口以保持编码口径一致。
            return PyTextFromUtf8(v.s.c_str(), (Py_ssize_t)v.s.size());
        case MpValue::BIN:
            return PyBytes_FromStringAndSize(v.s.data(), (Py_ssize_t)v.s.size());
        case MpValue::ARRAY: {
            PyObject* list = PyList_New((Py_ssize_t)v.arr.size());
            if (!list) return NULL;
            for (size_t i = 0; i < v.arr.size(); ++i) {
                PyObject* item = ValueToPy(v.arr[i]);
                if (!item) {
                    Py_DECREF(list);   // 未写入的槽位由 Py_DECREF 回收
                    return NULL;
                }
                PyList_SetItem(list, (Py_ssize_t)i, item);   // 窃取引用
            }
            return list;
        }
        case MpValue::MAP: {
            PyObject* dict = PyDict_New();
            if (!dict) return NULL;
            for (size_t i = 0; i < v.map.size(); ++i) {
                PyObject* k = ValueToPy(v.map[i].first);
                PyObject* val = k ? ValueToPy(v.map[i].second) : NULL;
                if (!k || !val) {
                    Py_XDECREF(k);
                    Py_XDECREF(val);
                    Py_DECREF(dict);
                    return NULL;
                }
                const int rc = PyDict_SetItem(dict, k, val);   // 不窃取引用
                Py_DECREF(k);
                Py_DECREF(val);
                if (rc < 0) {
                    Py_DECREF(dict);
                    return NULL;
                }
            }
            return dict;
        }
    }
    Py_INCREF(Py_None);
    return Py_None;
}

// 触发 uid2id：真身 `engine.trigger("uid2id", resp[1][1])`。
// ⚠ **原样交付，不得再包一层 list**：真身 `engine.trigger(name, x)` 把第 2 个实参**直接**
//   作为 handler 的第 1 个位置参数（真身所有 handler 都是单参签名 —— `init.py` 的
//   `_on_rpc(args)`/`_on_start_game(args)`/`_do_mcp_compile(args)`，且 `_on_rpc` 内部用
//   `args[0]` 取载荷），engine 既不展开也不校验类型。uid2id 的实参本来就是服务端下发的
//   映射/标量（真身用例 c_cmd_map ⇒ dict、c_cmd_scalar ⇒ str），包 list 会让插件收到
//   `[payload]` 而非 `payload`。
void TriggerUid2Id(const MpValue& arg) {
    PythonEventEngine engine;
    PyGILState_STATE gstate = PyGILState_Ensure();
    PyObject* obj = ValueToPy(arg);
    if (obj) {
        // 原样交付（见上方契约注释）：obj 直接作为 handler 的第 1 个位置参数。
        engine.trigger("uid2id", obj);   // 内部会再 Ensure 一次（可重入），并对 obj 做 INCREF
        Py_DECREF(obj);                  // 归还我们这一份
    } else {
        PyErr_Clear();
    }
    PyGILState_Release(gstate);
}

}  // namespace

namespace McpRpc {

using rpc::SendRpc;

bool HandlePayload(const std::string& payload, ConnectInstance* session) {
    // 实现通道：--impl=python ⇒ 四条框架命令也交回 Python 真身的 `_on_rpc`
    // （调用方在收到 false 时会照常派发 on_rpc，与「命令不认识」走同一条回退）。
    if (!Params::UseCpp()) return false;

    MpValue resp;
    if (!mp_unpack(payload, resp)) return false;   // 不是本模块能识别的形态，交回 Python
    const std::string cmd = (resp.is_array() && !resp.arr.empty()) ? ValueBytes(resp.arr[0])
                                                                  : std::string();

    // Params 是 GBK 字节（setting 模块经 PyTextFromGbk 交付），这里统一转 UTF-8，
    // 与真身 Python 侧 `str.encode('utf-8')` 的字节一致。
    const std::string uid_utf8 = WindowsEncodingConverter::gbkToUtf8(Params::UserID);
    const std::string engine_version = WindowsEncodingConverter::gbkToUtf8(Params::EngineVersion);
    const std::string patch_version = WindowsEncodingConverter::gbkToUtf8(Params::PatchVersion);

    long long uid_int = 0;
    try {
        uid_int = std::stoll(Params::UserID);
    } catch (...) {
        uid_int = 0;   // 真身 int() 会抛；uid 正常必为数字，此处按 windows 分支继续
    }

    const McpRpcLogic::RpcPlan plan = McpRpcLogic::PlanFor(
        resp, uid_utf8,
        uid_int,                                         // 平台分支阈值在逻辑层判定
        std::to_string(Params::PlayerEntityID),          // player_id（真身是 str）
        engine_version, patch_version,
        [](const std::string& in) { return Easy::decrypt_with_tail(in); },
        [](const std::string& in) { return Easy::encrypt_with_tail(in); });

    // 已构造的帧先发（畸形路径也可能已经发出第 1 帧，见 PlanFor 说明）。
    if (plan.frame_count >= 1) SendRpc(session, plan.frame0);
    if (plan.frame_count >= 2) SendRpc(session, plan.frame1);

    switch (plan.action) {
        case RpcAction::NotMine:
            LOG(LOG_VERBOSE, "[McpRpc] unknown on_rpc command, leaving for Python: ", cmd);
            return false;
        case RpcAction::Malformed:
            LOG(LOG_WARN, "[McpRpc] ", plan.reason);
            return true;
        case RpcAction::Uid2Id:
            if (plan.uid2id_arg) TriggerUid2Id(*plan.uid2id_arg);
            return true;
        case RpcAction::SendFrames:
            LOG(LOG_VERBOSE, "[McpRpc] on_rpc handled natively, frames=", plan.frame_count);
            return true;
    }
    return false;
}

}  // namespace McpRpc
