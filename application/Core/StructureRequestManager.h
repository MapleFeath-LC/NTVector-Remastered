#pragma once
#include "Packets/StructureTemplateDataRequest.h"
#include "Packets/StructureTemplateDataResponse.h"

#include <cstddef>
#include <cstdint>
#include <string>

class ConnectInstance;

//  StructureRequestManager（M47）：132/133 的「发一次、等一次」同步原语
// 配对键 = `structure_name`。服务端在 133 里**原样回填**请求里的名字
// 因此每次请求必须给一个在飞期内唯一的名字 —— 用 MakeUniqueName()。
// （完整说明见 _comment_backup 同名文件）
class StructureRequestManager
{
public:
    // 收包线程调用。body/len 是 133 的**负载**（不含包 ID 的 varint 前缀）。
    static void OnResponsePacket(const uint8_t* body, int32_t len);

    // 发送 132 并阻塞等待同名 133，直到解码成功或超时。
    //   conn   —— 必须非空且存活（调用方用 g_connection_snapshot() 取 shared_ptr 保活）
    //   size   —— 三轴都必须 > 0
    //   uid    —— settings.last_editing_player_unique_id（上游传机器人自身 uniqueID）
    // 失败时 err 给出**具体**原因（"not connected" / "timeout ..." / 解码错误原文）。
    static bool Request(ConnectInstance* conn,
                        const std::string& structureName,
                        const BlockPos& pos,
                        const BlockPos& size,
                        int64_t lastEditingPlayerUniqueId,
                        DecodedStructure& out,
                        std::string& err,
                        int timeoutMs);

    // 唯一名（"vecStruct<递增序号>"）。用 ASCII 字母数字，避开服务端可能的名字过滤。
    static std::string MakeUniqueName();

    // 断线时清空所有等待中的请求。等待者各自由超时退出，不会永久挂住。
    static void ClearPending();

    // 在飞请求数（排障 / 守门器用）。
    static size_t PendingCount();
};
