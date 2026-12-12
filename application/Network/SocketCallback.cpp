#include "SocketCallback.h"
#include "ConnectInstance.h"
#include "Logger.h"
#include <sstream>
#include <iomanip>

SocketCallback::SocketCallback(ConnectInstance* ctx)
    : m_ctx(ctx)
    , lostConnectCallback_(nullptr) {
}

// 新版新增的对外接口。写侧：与注册/移除回调同一把写锁，保证与接收线程的读不竞争。
void SocketCallback::setLostConnectCallback(LostConnectCallback callback) {
    std::unique_lock<std::shared_mutex> lock(m_mtx);
    lostConnectCallback_ = std::move(callback);
}

// 读锁内取回调副本，锁外执行：接收线程的传输丢失分支调用，
// 不持锁执行任意代码；回调内再注册/移除回调也不会死锁。
void SocketCallback::fireLostConnectCallback(const std::string& reason) {
    LostConnectCallback cb;
    {
        std::shared_lock<std::shared_mutex> lock(m_mtx);
        cb = lostConnectCallback_;
    }
    if (!cb) return;
    try {
        cb(reason);
    }
    catch (const std::exception& e) {
        if (Logger::getInstance().isEnabled(LOG_ERROR)) {
            Logger::getInstance().log(LOG_ERROR,
                std::string("LostConnectCallback exception: ") + e.what());
        }
    }
    catch (...) {
        // 用户回调的异常绝不能影响传输丢失处理的后续步骤
    }
}

void SocketCallback::registerReceiveCallback(uint32_t sid, ReceiveCallback callback) {
    std::unique_lock<std::shared_mutex> lock(m_mtx);
    // emplace 遇到同 ID 会静默丢弃新回调（旧回调继续生效，调用方却以为已替换）。
    // 用 insert_or_assign 明确「后注册覆盖先注册」。
    receiveCallbacks_.insert_or_assign(sid, std::move(callback));
}

void SocketCallback::removeReceiveCallback(uint32_t sid) {
    std::unique_lock<std::shared_mutex> lock(m_mtx);
    receiveCallbacks_.erase(sid);
}

bool SocketCallback::tryGetCallback(uint32_t sid, ConnectInstance** outCtx, ReceiveCallback* outCb) const {
    std::shared_lock<std::shared_mutex> lock(m_mtx);
    auto it = receiveCallbacks_.find(sid);
    if (it == receiveCallbacks_.end()) {
        return false;
    }
    if (outCtx) *outCtx = m_ctx;
    if (outCb) *outCb = it->second;
    return true;
}

bool SocketCallback::invokeCallback(uint32_t sid, const uint8_t* data, size_t length) {
    // 热路径（每个收到的包都会走到这里）。tryGetCallback() 一次读锁同时取出上下文与回调
    // 副本，锁已释放后再决定是否拷贝 —— 未注册回调的包（绝大多数）直接返回。
    ConnectInstance* ctx = nullptr;
    ReceiveCallback cb;
    if (!tryGetCallback(sid, &ctx, &cb)) {
        return false;
    }
    if (!cb) {
        return false;
    }
    // payload 缓冲用 thread_local 复用（与 ConnectInstance::HandlePacket 同一手法）：
    // 有 C++ 回调注册的热包（每 tick 的 PlayerAuthInput 等）原为每包一次堆分配。
    // 【重入保护】回调若在同线程内再次进入本函数，复用缓冲会被内层 clear/assign 覆盖，
    // 而外层回调仍持有其 const& ⇒ 读到的是内层数据。故只在最外层（depth==1）复用，
    // 重入时回退到局部对象，两种情形语义一致。
    thread_local std::vector<uint8_t> t_paramlist;
    thread_local int t_invoke_depth = 0;
    struct InvokeDepthGuard {
        int& d;
        explicit InvokeDepthGuard(int& v) : d(v) { ++d; }
        ~InvokeDepthGuard() { --d; }
    } invoke_depth_guard(t_invoke_depth);
    std::vector<uint8_t> local_paramlist;
    std::vector<uint8_t>& paramlist = (t_invoke_depth == 1) ? t_paramlist : local_paramlist;
    paramlist.clear();
    if (data && length > 0) {
        paramlist.assign(data, data + length);
    }
    // 锁外执行回调：回调若再触发注册/移除不会自锁
    try {
        cb(ctx, paramlist);
        return true;
    }
    catch (const std::exception& e) {
        if (Params::logger && Logger::getInstance().isEnabled(LOG_ERROR)) {
            Logger::getInstance().log(LOG_ERROR, std::string("CallBackException(sid=") +
                std::to_string(sid) + "): " + e.what());
        }
        return false;
    }
}