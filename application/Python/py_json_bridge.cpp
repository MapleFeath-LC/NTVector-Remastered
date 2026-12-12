// py_json_bridge.cpp —— 共享 JSON -> Python 桥（声明与设计说明见 py_json_bridge.h）
#include <Python.h>
#include "py_json_bridge.h"
#include "json/json.h"

// 递归深度上限：防畸形/自引用 JSON 打爆 C 栈（Python 侧无 try/except 可救）。64 层远超真实负载。
static const int kJsonToPyMaxDepth = 64;

PyObject* JsonValueToPy(const Json::Value& v, int depth) {
    if (depth > kJsonToPyMaxDepth) {
        PyErr_SetString(PyExc_RecursionError, "JSON nesting too deep when converting to Python object");
        return NULL;
    }
    if (v.isString()) {
        // asCString() 在含内嵌 NUL 时也会以 '\0' 截断；用 data()+size() 保证二进制安全
        return PyUnicode_FromStringAndSize(v.asCString(), (Py_ssize_t)v.size());
    }
    if (v.isBool()) return PyBool_FromLong(v.asBool() ? 1 : 0);
    if (v.isInt() || v.isUInt() || v.isInt64() || v.isUInt64()) return PyLong_FromLongLong(v.asInt64());
    if (v.isDouble()) return PyFloat_FromDouble(v.asDouble());
    if (v.isArray()) {
        PyObject* list = PyList_New((Py_ssize_t)v.size());
        if (!list) return NULL;
        for (Json::ArrayIndex i = 0; i < v.size(); i++) {
            PyObject* item = JsonValueToPy(v[i], depth + 1);
            if (!item) {          // 已设置异常
                Py_DECREF(list);
                return NULL;
            }
            // PyList_SetItem 窃取 item 引用，且 PyList_New 预置 NULL 槽位，失败时同样接手释放
            if (PyList_SetItem(list, (Py_ssize_t)i, item) != 0) {
                Py_DECREF(item);
                Py_DECREF(list);
                return NULL;
            }
        }
        return list;
    }
    if (v.isObject()) {
        PyObject* dict = PyDict_New();
        if (!dict) return NULL;
        for (auto it = v.begin(); it != v.end(); ++it) {
            PyObject* val = JsonValueToPy(*it, depth + 1);
            if (!val) {
                Py_DECREF(dict);
                return NULL;
            }
            // PyDict_SetItemString 不窃取 value 引用，需自行 DECREF
            int rc = PyDict_SetItemString(dict, it.key().asCString(), val);
            Py_DECREF(val);
            if (rc != 0) {
                Py_DECREF(dict);
                return NULL;
            }
        }
        return dict;
    }
    Py_RETURN_NONE;
}

PyObject* JsonStrToPy(const char* json_text) {
    if (!json_text || !*json_text) Py_RETURN_NONE;
    Json::Value root;
    Json::Reader rd;
    if (!rd.parse(json_text, root)) Py_RETURN_NONE;
    return JsonValueToPy(root, 0);   // 可能为 NULL（异常已设）
}
