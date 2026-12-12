// ⚠ include 顺序在本 TU 是承重的，改动前请读完：
//  1. ConnectInstance.h 必须最先包含：它先拉 SLikeNet（winsock2.h → windows.h），这些 SDK
//     头必须在 `using namespace std;` 之前解析，否则与 C++17 std::byte 撞名（PacketBase.h
//     最后一行就是它，本文件经 StructureRequestManager.h → StructureTemplateDataRequest.h 间引）。
//  2. 不要自己补 #include <windows.h>：那会让 windows.h 先于 winsock2.h 进来，反而制造
//     sockaddr / fd_set / WSAData 一整片重定义。可对照 ConnectInstance.cpp 的可用顺序。
#include "ConnectInstance.h"

#include "StructureRequestManager.h"
#include "Logger.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <exception>
#include <map>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

namespace {

// 一次在飞请求。用 shared_ptr 持有：即使调用方在超时后立刻退出，
// 迟到回包触碰到的也只是这个已脱离表的对象，不会悬垂。
struct PendingRequest {
    std::mutex              m;
    std::condition_variable cv;
    bool                    done = false;
    bool                    ok   = false;
    std::string             err;
    DecodedStructure        decoded;
};

std::mutex g_pendingMutex;
std::map<std::string, std::shared_ptr<PendingRequest>> g_pending;
std::atomic<uint64_t> g_nameSeq{0};

} // namespace

std::string StructureRequestManager::MakeUniqueName()
{
    const uint64_t n = ++g_nameSeq;
    return std::string("vecStruct") + std::to_string(n);
}

void StructureRequestManager::OnResponsePacket(const uint8_t* body, int32_t len)
{
    if (!body || len <= 0) return;

    StructureTemplateDataResponse resp;
    // S46：服务端载荷是不可信输入 —— Deserializ 内部（JSON / NBT / 向量分配）可能
    // 抛出 std::bad_alloc 或 jsoncpp 的解析异常。本函数在收包线程上执行，未捕获的
    // 异常会直接 terminate 进程；且调用方之后还要归还 peer 缓冲，异常一旦穿透就
    // 跳过清理。这里就地收口：解码失败按「无匹配请求」处理，不触碰任何等待者。
    try {
        // ★ 不再整包拷一份：StructureTemplateDataResponse::Deserializ 只读，
        // 而 body 的生命周期由调用方（HandlePacket 的 packetdata）保证，
        // 整个调用期间都有效。结构模板响应可到 MB 级，
        // 原来那次整包 memcpy（1 MB ≈ 40～80 µs）是白费。
        resp.Deserializ(body, len);
    }
    catch (const std::exception& e) {
        LOG(LOG_ERROR, "[Structure] response decode threw: ", e.what(), " (len=", len, ")");
        return;
    }
    catch (...) {
        LOG(LOG_ERROR, "[Structure] response decode threw unknown exception (len=", len, ")");
        return;
    }

    std::shared_ptr<PendingRequest> pr;
    {
        std::lock_guard<std::mutex> lk(g_pendingMutex);
        const auto it = g_pending.find(resp.StructureName);
        if (it == g_pending.end()) return;   // 没人等 ⇒ 丢弃（同 neomega else 分支）
        pr = it->second;
        g_pending.erase(it);                 // 一次性：取完即删
    }

    {
        std::lock_guard<std::mutex> lk(pr->m);
        pr->done = true;
        pr->ok   = resp.Success && resp.Decoded.ok;
        if (!resp.Success) {
            pr->err = "server reported structure request failure";
        } else if (!resp.Decoded.ok) {
            pr->err = resp.Error.empty() ? std::string("structure decode failed") : resp.Error;
        }
        pr->decoded = std::move(resp.Decoded);
    }
    pr->cv.notify_all();
}

bool StructureRequestManager::Request(ConnectInstance* conn,
                                      const std::string& structureName,
                                      const BlockPos& pos,
                                      const BlockPos& size,
                                      int64_t lastEditingPlayerUniqueId,
                                      DecodedStructure& out,
                                      std::string& err,
                                      int timeoutMs)
{
    err.clear();
    if (!conn) { err = "not connected"; return false; }
    if (structureName.empty()) { err = "structure name must not be empty"; return false; }
    if (size.x <= 0 || size.y <= 0 || size.z <= 0) { err = "size must be positive"; return false; }
    if (timeoutMs <= 0) timeoutMs = 3000;

    auto pr = std::make_shared<PendingRequest>();
    {
        std::lock_guard<std::mutex> lk(g_pendingMutex);
        if (g_pending.find(structureName) != g_pending.end()) {
            err = "duplicate structure name already in flight: " + structureName;
            return false;
        }
        // ⚠ 必须先登记再发包：反过来的话，服务端快到「发完立刻回」时
        //   回包会先于登记到达 ⇒ 被当成「没人等」丢弃 ⇒ 调用方死等超时。
        g_pending[structureName] = pr;
    }

    StructureTemplateDataRequest req;
    req.StructureName             = structureName;
    req.Position                  = pos;
    req.Size                      = size;
    req.Offset                    = BlockPos{0, 0, 0};
    req.LastEditingPlayerUniqueID = lastEditingPlayerUniqueId;
    req.RequestType               = StructureTemplateDataRequest::kRequestExportFromSave;
    conn->WritePacket(req);

    bool ok = false;
    {
        std::unique_lock<std::mutex> lk(pr->m);
        ok = pr->cv.wait_for(lk, std::chrono::milliseconds(timeoutMs),
                             [&pr] { return pr->done; });
    }

    // 无论成败都摘表：
    //   * 成功路径 OnResponsePacket 已摘（这里 erase 是幂等 no-op）；
    //   * 超时路径必须摘，否则这个名字会永久占位，重试会撞上
    //     "duplicate structure name already in flight"。
    {
        std::lock_guard<std::mutex> lk(g_pendingMutex);
        const auto it = g_pending.find(structureName);
        if (it != g_pending.end() && it->second == pr) g_pending.erase(it);
    }

    if (!ok) {
        err = "timeout in getting structure response";
        return false;
    }
    if (!pr->ok) {
        err = pr->err.empty() ? std::string("structure request failed") : pr->err;
        return false;
    }

    out = std::move(pr->decoded);
    return true;
}

void StructureRequestManager::ClearPending()
{
    std::vector<std::shared_ptr<PendingRequest>> dropped;
    {
        std::lock_guard<std::mutex> lk(g_pendingMutex);
        dropped.reserve(g_pending.size());
        for (auto& kv : g_pending) dropped.push_back(std::move(kv.second));
        g_pending.clear();
    }
    // ★ 只清表不够：等待方卡在 cv.wait_for(pr->m)，回包永远不会再来，
    //   就只能白等到自己那 3s 超时（断线瞬间的「实读对账」正是这条路径）。
    //   这里逐个置 done + 唤醒，等待方立刻拿到 "connection lost" 退出。
    //   锁序：g_pendingMutex 已释放，再取 pr->m —— 与 OnResponsePacket 同序。
    for (auto& pr : dropped) {
        if (!pr) continue;
        {
            std::lock_guard<std::mutex> lk(pr->m);
            pr->done = true;
            pr->ok   = false;
            if (pr->err.empty()) pr->err = "connection lost while waiting structure response";
        }
        pr->cv.notify_all();
    }
    if (!dropped.empty()) {
        LOG(LOG_WARN, "[StructureRequestManager] 断线清理在飞结构请求 ", (int)dropped.size(), " 个");
    }
}

size_t StructureRequestManager::PendingCount()
{
    std::lock_guard<std::mutex> lk(g_pendingMutex);
    return g_pending.size();
}
