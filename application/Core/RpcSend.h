#pragma once
// PyRpc 发送的共用封装。
// 进服初始化（GameStartup.cpp）与 MCP RPC 分派（McpRpcHandler.cpp）
// 原先各有一份完全相同的 SendRpc 实现，这里收敛为唯一版本。

#include <string>

#include "Network/ConnectInstance.h"
#include "Packets/PyRpc.h"

namespace rpc {

// 发一帧 PyRpc（等价真身 `engine.rpc(...)`）。
inline void SendRpc(ConnectInstance* session, const std::string& payload) {
    if (!session) return;
    PyRpc out;
    out.rpcdata = payload;
    session->WritePacket(out);
}

} // namespace rpc
