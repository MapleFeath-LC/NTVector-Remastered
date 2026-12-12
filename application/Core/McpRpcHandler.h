#pragma once
//  McpRpcHandler —— 框架级 RPC 命令的 C++ 原生实现
//  真身：部署侧 `source/init.py` 的 `_on_rpc`（PyRpc 包 ID 200 载荷的分发）。
//  ⚠ 载荷是**不可信的服务端数据**：解析失败、字段缺失、长度越界一律只记日志并
//  ⚠ `--impl=python` 时本模块**整体退让**（HandlePayload 首行即返回 false），

#include <string>

class ConnectInstance;

namespace McpRpc {

// 尝试以 C++ 处理一条 PyRpc 载荷。
//   返回 true  —— 命令已识别、由本模块负责（无论成功与否），调用方**不应**再派发 on_rpc。
//   返回 false —— 非本模块负责的命令（或载荷根本无法解析为数组），调用方按原逻辑派发。
bool HandlePayload(const std::string& payload, ConnectInstance* session);

}  // namespace McpRpc
