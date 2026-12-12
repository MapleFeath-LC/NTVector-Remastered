#pragma once
// engine_internal.h —— engine.cpp / engine_container.cpp / engine_movement.cpp
// 共用的内部辅助实现。原先是 engine.cpp 的 file-local static，拆文件后改为
// inline：语义不变（每个 TU 各自内联，不导出符号）。

#include <Python.h>
#include "py_json_bridge.h"   // JsonValueToPy（带递归上限）
#include <cstdint>
#include <cstdlib>
#include <map>
#include <string>
#include <vector>

#include <json/json.h>

#include "ClientInstance.h"   // ClientInstance / g_client_instance
#include "ErrorPython.h"      // SetApiError / ApiNotReadyError / ApiDisconnectedError
#include "Py3Compat.h"

// 「未就绪」错误的两分（B3/B4）。原先所有 `!ci || !ci->getLocalPlayer()` 分支都抛同一个
// ApiConnectionError，插件无法区分两种应对完全相反的状态：
//   * 从未进入游戏（主菜单 / 还没收到 StartGame）→ ApiNotReadyError：应等待、不计数
//   * 进过游戏之后掉线 / 被拆线                → ApiDisconnectedError：应重连 / 告警
// 两者都继承 ApiConnectionError，既有 `except api_errors.ConnectionError` 继续生效。
inline void SetNotReadyError() {
    ClientInstance* ci = g_client_instance;
    if (ci && ci->WasInGameThisSession()
        && (ci->isDisconnected() || !ci->getInstanceShared())) {
        SetApiError(ApiDisconnectedError, "disconnected from the game server");
        return;
    }
    SetApiError(ApiNotReadyError, "client instance is not ready (not in game yet)");
}

inline std::string HexEncode(const std::vector<uint8_t>& data) {
    static const char* hex = "0123456789abcdef";
    std::string out;
    out.reserve(data.size() * 2);
    for (uint8_t b : data) {
        out.push_back(hex[b >> 4]);
        out.push_back(hex[b & 0x0F]);
    }
    return out;
}

inline void dict_set_item(PyObject* dict, const char* key, PyObject* value) {
    // PyDict_SetItemString 需要非 NULL 的 key/value；构造失败时 value 可能是 NULL，
    // 此时 PyDict_SetItemString 会返回 -1 而 Py_DECREF(NULL) 直接崩进程。
    if (!dict || !value) {
        Py_XDECREF(value);
        PyErr_Clear();   // 上层按"字段缺失"处理，不让分配失败污染后续调用
        return;
    }
    PyDict_SetItemString(dict, key, value);
    Py_DECREF(value);
}

// 从 FlattenNbt 的扁平键里取整数字段：`Items.[0].Count` 这类键的值是十进制字符串。
inline int flat_int(const std::map<std::string, std::string>& f, const std::string& key, int defVal) {
    std::map<std::string, std::string>::const_iterator it = f.find(key);
    if (it == f.end()) return defVal;
    const char* s = it->second.c_str();
    char* end = nullptr;
    long v = std::strtol(s, &end, 10);
    return (end == s) ? defVal : (int)v;
}

// jsoncpp -> Python（dict/list/str/int/float/bool/None）。
//
// 本来这里又有一份完整的递归转换，而 Python/py_json_bridge.cpp 已经有
// JsonValueToPy(v, depth)。两份实现的语义**已经分岔**：
//   · py_json_bridge 版有 64 层递归上限（kJsonToPyMaxDepth），防畸形/自引用 JSON 打爆 C 栈；
//   · 本文件这份没有任何度限，engine_query / engine_command 走的正是这条无闸门路径。
// 收敛为对 JsonValueToPy 的转发，两个入口行为一致。
inline PyObject* EngineJsonToPy(const Json::Value& v) {
    return JsonValueToPy(v, 0);
}
