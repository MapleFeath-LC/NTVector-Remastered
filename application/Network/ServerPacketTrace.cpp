#include "ServerPacketTrace.h"
#include "PacketBase.h"       // 包 ID 宏（Disconnect / Text / CommandOutput ...）
#include "StartupParams.h"    // Params::serverTrace（--no-server-trace）
#include "Logger.h"
#include "Core/TimeUtils.h"   // 与其它模块共用的 NowMs

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <ctime>
#include <deque>
#include <filesystem>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace {

// 单次运行的文件上限。到顶后写一句封口说明并停止接收新行：
// 长时间挂机 + 区块流式下发时，入站量可达数 MB/s，无上限会写满磁盘。
constexpr size_t kCapBytes = 64ull * 1024 * 1024;

// 待写队列上限。收包线程只入队；队列满时丢弃并计数，绝不阻塞收包。
constexpr size_t kQueueCapBytes = 16ull * 1024 * 1024;

// 每个包最多记录的 payload 字节数。区块/大包只看 ID 与大小即可，
// 小包（Disconnect / Text / CommandOutput）通常远小于此值，能完整保留。
// 单包 hex 记录上限。原为 1024，导致 StartGame（1087 字节）尾部 63 字节丢失、
// 回放时只能补 0（客户端解析失败）。抬到 8192 后重新抓包即可拿到完整 StartGame。
constexpr size_t kHexLimit = 8192;

// ---- 高频包限流 ----
// 一次导入的实测分布（16073 行）：PyRpc(200) 7610 + MovePlayer(19) 3261
// 合计 67%。这两个包都是**周期性**的（心跳/移动/进度条），逐条记 hex 既淹掉
// 真正要看的那几十个包，又把文件额度按 MB/s 烧光 —— 到顶封口后后面的断线
// 现场就什么都记不到了。
//
// 策略：每个包号先原样记 kPerIdQuota 条，之后只累计计数，每 kDropReportEvery
// 条丢弃打一行汇总。诊断需要看全部时用 --server-trace-full 关掉限流。
constexpr size_t kPerIdQuota = 24;
constexpr size_t kDropReportEvery = 500;
constexpr uint32_t kHighFreqIds[] = { 19 /*MovePlayer*/, 200 /*PyRpc*/ };

// 无数据时的定时 flush 间隔（崩溃/被强杀时最多丢这么久的尾部）。
constexpr int kFlushIntervalMs = 250;

const char kTraceFile[] = "server_packets.log";

const char* PacketName(uint32_t id) {
    switch (id) {
        case IDDisconnect:      return "Disconnect";
        case IDText:            return "Text";
        case IDCommandOutput:   return "CommandOutput";
        case IDPlayStatus:      return "PlayStatus";
        case IDStartGame:       return "StartGame";
        case IDPyRpc:           return "PyRpc";
        case IDSubChunk:        return "SubChunk";
        case IDUpdateBlock:     return "UpdateBlock";
        case IDSetTime:         return "SetTime";
        default:                return "Unknown";
    }
}

using timeutil::NowMs;

// 单例写线程。收包线程只调 Push()；文件打开/写入/flush/封口全部在本线程。
class Writer {
public:
    Writer() {
        startMs_ = NowMs();
        std::string abs = std::filesystem::absolute(kTraceFile).string();
        file_ = std::fopen(kTraceFile, "w");
        if (!file_) {
            disabled_.store(true, std::memory_order_release);
            LOG(LOG_ERROR, "[rx-trace] 无法创建 ", abs, "，入站包记录已停用");
            return;
        }
        // 文件头写清楚口径，避免事后不知道时间基准与截断规则。
        std::time_t now = std::time(nullptr);
        std::tm tm_buf{};
#ifdef _WIN32
        localtime_s(&tm_buf, &now);
#else
        localtime_r(&now, &tm_buf);
#endif
        std::fprintf(file_,
            "# Server packet trace (one run per file), start=%04d-%02d-%02d %02d:%02d:%02d\n"
            "# format: +<ms since start> id=<id>(<name>) size=<bytes> hex=<first %zu bytes>\n"
            "# cap=%zu MiB; enable: --server-trace\n",
            tm_buf.tm_year + 1900, tm_buf.tm_mon + 1, tm_buf.tm_mday,
            tm_buf.tm_hour, tm_buf.tm_min, tm_buf.tm_sec,
            kHexLimit, kCapBytes >> 20);
        std::fflush(file_);
        LOG(LOG_SERVER, "[rx-trace] 服务端入站包记录已开启: ", abs,
            "（上限 ", (kCapBytes >> 20), " MiB）");
        thread_ = std::thread(&Writer::Loop, this);
    }

    ~Writer() { Shutdown(); }

    // 可重入：atexit 与析构都可能调用。置位 stopping_ 后 Push 不会再入队，
    // 但对象本身保持存活（见 Instance 的有意泄漏），退出期仍在收包的线程是安全的。
    void Shutdown() {
        {
            std::lock_guard<std::mutex> lock(mtx_);
            stopping_ = true;
        }
        cv_.notify_all();
        if (thread_.joinable() && thread_.get_id() != std::this_thread::get_id()) {
            thread_.join();
        }
    }

    bool Active() const {
        return !disabled_.load(std::memory_order_acquire) &&
               !stopped_.load(std::memory_order_acquire);
    }

    void Push(std::string line) {
        if (!Active()) return;
        std::lock_guard<std::mutex> lock(mtx_);
        if (stopping_ || stopped_.load(std::memory_order_relaxed)) return;
        const size_t bytes = line.size();
        if (queuedBytes_ + bytes > kQueueCapBytes) {
            dropped_.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        queuedBytes_ += bytes;
        queue_.emplace_back(std::move(line));
        cv_.notify_one();   // 断线尾注要尽快落盘
    }

private:
    void Loop() {
        std::deque<std::string> batch;
        while (true) {
            size_t batchBytes = 0;
            {
                std::unique_lock<std::mutex> lock(mtx_);
                cv_.wait_for(lock, std::chrono::milliseconds(kFlushIntervalMs), [&] {
                    return stopping_ || !queue_.empty();
                });
                batch.swap(queue_);
                queuedBytes_ = 0;
                batchBytes = 0;
                if (stopping_ && batch.empty()) break;
            }

            for (const auto& line : batch) batchBytes += line.size();
            if (!batch.empty() && file_) {
                for (const auto& line : batch) {
                    std::fputs(line.c_str(), file_);
                    std::fputc('\n', file_);
                }
                underCap_ += batchBytes;
                if (underCap_ > kCapBytes) {
                    std::fprintf(file_,
                        "# trace capped at %zu MiB (dropped=%zu); restart to start a fresh file\n",
                        kCapBytes >> 20, dropped_.load(std::memory_order_relaxed));
                    stopped_.store(true, std::memory_order_release);
                }
            }
            if (file_) std::fflush(file_);
            batch.clear();

            if (stopped_.load(std::memory_order_acquire)) {
                if (file_) {
                    std::fclose(file_);
                    file_ = nullptr;
                }
                LOG(LOG_WARN, "[rx-trace] 入站包记录已封口（到达上限），后续包不再记录");
                break;
            }
        }
        if (file_) {
            std::fflush(file_);
            std::fclose(file_);
            file_ = nullptr;
        }
    }

    std::mutex mtx_;
    std::condition_variable cv_;
    std::deque<std::string> queue_;
    size_t queuedBytes_ = 0;
    size_t underCap_ = 0;
    int64_t startMs_ = 0;
    std::thread thread_;
    std::FILE* file_ = nullptr;
    bool stopping_ = false;   // 受 mtx_ 保护：析构时置位并唤醒写线程
    std::atomic<bool> disabled_{ false };
    std::atomic<bool> stopped_{ false };
    std::atomic<size_t> dropped_{ 0 };

public:
    int64_t startMs() const { return startMs_; }
};

Writer* g_writer = nullptr;

void ShutdownTraceWriter() {
    if (g_writer) g_writer->Shutdown();
}

Writer& Instance() {
    // 有意泄漏单例：收包线程是 detach 的，退出期若析构 Writer，仍在 Record 的
    // 线程会访问已析构的 mutex / FILE*。对象活到进程结束即可，收尾走 atexit
    // （Shutdown 只封口 + join 写线程，不销毁成员）。
    static Writer* writer = [] {
        Writer* w = new Writer();
        g_writer = w;
        std::atexit(ShutdownTraceWriter);
        return w;
    }();
    return *writer;
}

} // namespace

namespace ServerPacketTrace {

// 按包号的记录配额。返回 false 表示本条应被折叠（只计数）。
//
// 用固定大小数组而不是 unordered_map：包号是 0..1023 的小整数，数组查表没有
// 哈希、没有分配，收包热路径上代价可以忽略；被限流的包（PyRpc / MovePlayer）
// 恰恰是每秒几十上百条的那两个。
namespace {

constexpr uint32_t kIdSlotCount = 1024;

struct IdQuota {
    std::atomic<uint32_t> kept{ 0 };
    std::atomic<uint32_t> dropped{ 0 };
};

IdQuota g_idQuota[kIdSlotCount];

bool IsHighFreq(uint32_t id) {
    for (uint32_t v : kHighFreqIds) if (v == id) return true;
    return false;
}

// 限额判定 + 丢弃计数 + 到点汇总，全部集中在这一个函数里，
// 让 Record / RecordTx 两处只写一行调用，避免两处逻辑漂移。
bool ShouldKeep(uint32_t id, size_t size, bool isTx) {
    if (Params::serverTraceFull) return true;
    if (!IsHighFreq(id)) return true;
    if (id >= kIdSlotCount) return true;
    IdQuota& q = g_idQuota[id];
    const uint32_t kept = q.kept.fetch_add(1, std::memory_order_relaxed);
    if (kept < kPerIdQuota) return true;
    const uint32_t dropped = q.dropped.fetch_add(1, std::memory_order_relaxed) + 1;
    // 每丢满一批补一行汇总，证明「这里被折叠过」而不是「没收到」。
    if (dropped % kDropReportEvery == 0) {
        char note[192];
        std::snprintf(note, sizeof note,
                      "# 限流汇总 %s id=%u 已折叠 %u 条（每条约 %zu 字节）；"
                      "--server-trace-full 可全量记录\n",
                      isTx ? "tx" : "rx", id, dropped, size);
        Instance().Push(std::string(note));
    }
    return false;
}

} // namespace

void Record(uint32_t packetId, const uint8_t* payload, size_t size) {
    // 默认关闭判断放在最前：关闭时热路径只剩一次布尔读取。
    if (!Params::serverTrace) return;
    Writer& writer = Instance();
    if (!writer.Active()) return;
    if (!ShouldKeep(packetId, size, false)) return;

    char head[160];
    std::snprintf(head, sizeof head, "+%lldms id=%u(%s) size=%zu hex=",
                  (long long)(NowMs() - writer.startMs()), packetId,
                  PacketName(packetId), size);

    std::string line(head);
    const size_t n = size < kHexLimit ? size : kHexLimit;
    line.reserve(line.size() + n * 3 + 64);
    static const char kHex[] = "0123456789abcdef";
    for (size_t i = 0; i < n; ++i) {
        const uint8_t b = payload[i];
        line.push_back(kHex[b >> 4]);
        line.push_back(kHex[b & 0x0f]);
        line.push_back(' ');
    }
    if (size > n) {
        line += "<omitted " + std::to_string(size - n) + " bytes>";
    }
    writer.Push(std::move(line));
}

// 出站包记录：与入站同一份文件、同一写线程，行首标 tx 便于区分方向。
// 目的：服务端报 "readNoHeader failed! packetId: 77" 时，必须能看见**我方到底发了
// 什么字节**。此前只有入站记录，无法证明是我方编码错位还是服务端解析错位。
void RecordTx(uint32_t idHint, const uint8_t* data, size_t size) {
    if (!Params::serverTrace) return;
    Writer& writer = Instance();
    if (!writer.Active()) return;

    // idHint 为 0 时从数据里解 varint 包头（WritePacket(vector/string) 这类
    // 调用方不传 ID 的路径也能记上真实包号）。
    uint32_t id = idHint;
    if (id == 0 && data && size > 0) {
        uint64_t v = 0;
        int shift = 0;
        for (size_t i = 0; i < size && i < 5; i++) {
            v |= (uint64_t)(data[i] & 0x7F) << shift;
            if (!(data[i] & 0x80)) { id = (uint32_t)v; break; }
            shift += 7;
        }
    }

    if (!ShouldKeep(id, size, true)) return;

    char head[160];
    std::snprintf(head, sizeof head, "+%lldms tx id=%u(%s) size=%zu hex=",
                  (long long)(NowMs() - writer.startMs()), id,
                  PacketName(id), size);

    std::string line(head);
    const size_t n = size < kHexLimit ? size : kHexLimit;
    line.reserve(line.size() + n * 3 + 64);
    static const char kHex[] = "0123456789abcdef";
    for (size_t i = 0; i < n; ++i) {
        const uint8_t b = data[i];
        line.push_back(kHex[b >> 4]);
        line.push_back(kHex[b & 0x0f]);
        line.push_back(' ');
    }
    if (size > n) {
        line += "<omitted " + std::to_string(size - n) + " bytes>";
    }
    writer.Push(std::move(line));
}

// 出站**已分帧批量**记录（engine.settingscommand_batch 一帧一包）。
// 首字节是「第一帧的载荷长度」而不是包号，所以单独一条，不套 PacketName。
void RecordTxFramed(const uint8_t* data, size_t size) {
    if (!Params::serverTrace) return;
    Writer& writer = Instance();
    if (!writer.Active()) return;

    char head[160];
    std::snprintf(head, sizeof head, "+%lldms tx framed-batch size=%zu hex=",
                  (long long)(NowMs() - writer.startMs()), size);

    std::string line(head);
    const size_t n = size < kHexLimit ? size : kHexLimit;
    line.reserve(line.size() + n * 3 + 64);
    static const char kHex[] = "0123456789abcdef";
    for (size_t i = 0; i < n; ++i) {
        const uint8_t b = data[i];
        line.push_back(kHex[b >> 4]);
        line.push_back(kHex[b & 0x0f]);
        line.push_back(' ');
    }
    if (size > n) {
        line += "<omitted " + std::to_string(size - n) + " bytes>";
    }
    writer.Push(std::move(line));
}

void MarkDisconnect(int reason, const std::string& reasonName, const std::string& message) {
    if (!Params::serverTrace) return;
    Writer& writer = Instance();
    if (!writer.Active()) return;

    // 服务端 message 可能带换行（多行踢出提示），压成一行保证每条记录可逐行解析。
    std::string msg = message;
    for (char& c : msg) {
        if (c == '\n' || c == '\r') c = ' ';
    }

    std::string line = "# DISCONNECT at +";
    line += std::to_string(NowMs() - writer.startMs());
    line += "ms reason=" + std::to_string(reason) + "(" + reasonName + ")";
    if (!msg.empty()) line += " message=\"" + msg + "\"";
    writer.Push(std::move(line));
}

} // namespace ServerPacketTrace
