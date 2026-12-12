#pragma once
//  py_json_bridge.h —— Json::Value <-> Python 对象 的共享桥
// engine 与 tooldelta 都要做 JSON -> Python 转换，复制一份会出现两套语义（递归深度上限、
// 二进制字符串处理），故提升为共享层。
// 线程约定：两个函数都会创建 Python 对象，**调用方必须已持有 GIL**。

#include <Python.h>

namespace Json { class Value; }   // 前置声明，不把 jsoncpp 头暴露给每个包含者

// Json::Value -> Python 对象（新引用；失败返回 NULL 且异常已设置）。
// string 用 data()+size() 构造（二进制安全）；int/double/bool 分别转 int/float/bool；
// array->list，object->dict，其它->None。超过深度上限抛 RecursionError（防畸形 JSON 打爆 C 栈）。
PyObject* JsonValueToPy(const Json::Value& v, int depth = 0);

// JSON 文本 -> Python 对象。
// 空串 / NULL / 解析失败 → None（**不**设置异常，便于「无响应」与「坏响应」同路处理）；
// 解析成功但转换失败（内存不足）→ NULL 且异常已设置。
PyObject* JsonStrToPy(const char* json_text);
