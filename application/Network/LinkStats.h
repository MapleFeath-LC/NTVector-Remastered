#pragma once
// 网络链路检查：本客户端 <-> 当前所连游戏服务端 之间的链路质量采样与报告格式。
//
//      包视为协议违规（bad_packet ⇒ 直接断线），「主动灌流量测上行带宽」的代价
//      的字节数，而不是链路理论上限。想测理论上限必须换一条链路（另起 socket）。

#include <cstdint>
#include <string>

namespace linkstats {

// 一次采样的原始值。全部是「当前这一秒」或「连接至今累计」的只读量。
struct Sample {
    // ---- 连接 ----
    bool     connected = false;

    // ---- 往返延迟（毫秒；-1 表示尚无样本）----
    // 由 SLikeNet 的 ping 机制测得（它成对记录 pingAndClockDifferential）。
    int      rttLastMs = -1;
    int      rttAvgMs = -1;
    int      rttLowestMs = -1;

    // ---- 吞吐（每秒字节数，取自 SLikeNet 的 valueOverLastSecond）----
    // payload = 用户消息字节；wire = 含每消息/每数据报开销与可靠消息 ACK 的实际线路字节。
    // 两者的差额就是协议开销（分片头、ACK、序号等）。
    uint64_t upPayloadBps = 0;      // USER_MESSAGE_BYTES_SENT
    uint64_t downPayloadBps = 0;    // USER_MESSAGE_BYTES_RECEIVED_PROCESSED
    uint64_t upWireBps = 0;         // ACTUAL_BYTES_SENT
    uint64_t downWireBps = 0;       // ACTUAL_BYTES_RECEIVED
    uint64_t resentBps = 0;         // USER_MESSAGE_BYTES_RESENT（重传；持续非 0 = 链路在丢包）

    // ---- 链路质量（0.0 ~ 1.0）----
    double   lossLastSecond = 0.0;  // 最近一秒丢包率
    double   lossTotal = 0.0;       // 连接至今平均丢包率

    // ---- 发送侧积压与限速 ----
    double   bytesInSendBuffer = 0.0;        // 尚在发送缓冲中等待出去的字节
    uint64_t bytesInResendBuffer = 0;        // 等待 ACK / 待重传的字节
    uint32_t messagesInResendBuffer = 0;     // 等待 ACK / 待重传的消息数
    bool     limitedByCongestionControl = false;
    uint64_t bpsLimitByCongestionControl = 0;
    bool     limitedByOutgoingBandwidthLimit = false;
    uint64_t bpsLimitByOutgoingBandwidthLimit = 0;

    // ---- 本地发送队列（PacketBuffer，即「应用层写入 → 发送线程取走」之间）----
    uint64_t localQueuedBytes = 0;
    uint64_t localQueuedSegments = 0;
    uint64_t localBackpressureTimeouts = 0;  // 非 0 = 发送端持续落后于写入端

    // ---- 协议层包计数（连接至今累计）----
    uint64_t packetsSent = 0;
    uint64_t packetsReceived = 0;

    // ---- 采样窗口 ----
    double   uptimeSec = 0.0;       // 连接已保持的秒数
};

struct Report {
    bool        ok = false;         // error 为空即 true
    std::string platform;           // Windows / Linux / Termux(Android)
    std::string state;              // connected / not_connected
    std::string target;             // "host:port"；未连接时为空
    std::string error;              // 非空 = 本次采样不可用的原因
    Sample      sample;
};

// 人类可读报告（多行、UTF-8、无 ANSI 颜色）。
std::string FormatText(const Report& r);
// 单行 JSON。字段名与 Python 侧 tools.net_snapshot() 的 dict 键逐字一致，
// 便于「插件存 dict、运维拿 JSON」两侧对账。
std::string FormatJson(const Report& r);
// 平台标签，三平台可辨（用于确认同一份代码跑在哪条线上）。
const char* PlatformName();
// 本机时间戳 "YYYY-MM-DD HH:MM:SS"（C locale，不依赖环境变量）。
std::string LocalTimestamp();

}  // namespace linkstats
