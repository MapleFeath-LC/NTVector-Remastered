#pragma once
#include <functional>
#include <unordered_map>
#include <vector>
#include <cstdint>
#include <string>
#include <iostream>
#include <mutex>
#include <shared_mutex>

class ConnectInstance;  // 前置声明（原写法 "extern class X;" 是无效的 extern，MSVC C4091）
class SocketCallback {
public:
    // 连接丢失回调函数类型（新版新增的对外类型）。
    // 目前工程内无调用点；保留是为了让新版调用方可以原样编译。
    using LostConnectCallback = std::function<void(const std::string&)>;

    // 数据接收回调函数类型
    using ReceiveCallback = std::function<void(ConnectInstance*, const std::vector<uint8_t>&)>;

    SocketCallback(ConnectInstance*);
    ~SocketCallback() = default;

    // 设置连接丢失回调（新版新增的对外接口）
    void setLostConnectCallback(LostConnectCallback callback);

    // 触发连接丢失回调（锁外执行，异常不外抛）。无注册者时为空操作。
    void fireLostConnectCallback(const std::string& reason);

    // 注册接收回调（按消息ID）
    void registerReceiveCallback(uint32_t sid, ReceiveCallback callback);

    // 移除接收回调
    void removeReceiveCallback(uint32_t sid);

    // 执行回调（字节数组版本）
    bool invokeCallback(uint32_t sid, const uint8_t* data, size_t length);

    // 一次加锁完成三件事：查 sid 的回调、取上下文、取回调副本。found=true 时 *outCtx/*outCb
    // 有效且锁已释放（可在锁外执行回调）；found=false 时调用方应立即返回，不做任何拷贝。
    // 热路径统一入口：一次加锁完成查表 + 取上下文 + 取回调副本，锁外执行。
    // （原 hasCallback 只做「是否注册」的预检，其职责已被本函数取代：
    //   接收线程改为先 tryGetCallback，未注册就直接返回、不做任何拷贝。
    //   该函数在全库零调用点，已删除。）
    bool tryGetCallback(uint32_t sid, ConnectInstance** outCtx, ReceiveCallback* outCb) const;

private:
    // ⚠ 这里原先有一行 `friend class SocketCallback;` —— 类把自己声明为友元毫无意义
    // （类天然能访问自己的私有成员）。真正让 SocketCallback 访问到
    // ConnectInstance::self() 的是 ConnectInstance.h 里的 `friend class SocketCallback;`，
    // 已删掉这行误导性的自友元。

    ConnectInstance* m_ctx;
    LostConnectCallback lostConnectCallback_;
    std::unordered_map<uint32_t, ReceiveCallback> receiveCallbacks_;
    // 读多写少：接收线程每包都查，注册/移除仅在连接建立/Python 侧发生。
    // 此前无锁并发读写 unordered_map（emplace/erase 与 find 竞争）是未定义行为。
    mutable std::shared_mutex m_mtx;
};
