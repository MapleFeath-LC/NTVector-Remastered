#include "LinkStats.h"

#include <cstdio>
#include <ctime>

namespace linkstats {
namespace {

// 固定格式化的薄封装：所有输出都走 C locale 的 snprintf，
// 不读进程 locale —— 报告要能跨平台、跨环境逐字节比对。
template <typename... Args>
std::string Fmt(const char* fmt, Args... args) {
    char buf[512];
    std::snprintf(buf, sizeof(buf), fmt, args...);
    return std::string(buf);
}

// 字节数按 1024 进制给人类可读值（内存/缓冲口径）。
std::string HumanBytes(double bytes) {
    if (bytes < 1024.0) return Fmt("%.0f B", bytes);
    if (bytes < 1024.0 * 1024.0) return Fmt("%.2f KiB", bytes / 1024.0);
    return Fmt("%.2f MiB", bytes / (1024.0 * 1024.0));
}

std::string HumanRate(uint64_t bps) {
    const double b = static_cast<double>(bps);
    if (b < 1024.0) return Fmt("%.0f B/s", b);
    if (b < 1024.0 * 1024.0) return Fmt("%.2f KiB/s", b / 1024.0);
    return Fmt("%.2f MiB/s", b / (1024.0 * 1024.0));
}

// Mbit/s 用 1e6 而非 2^20：与网卡 / 运营商口径一致，避免被读成 MiB。
std::string MbitRate(uint64_t bps) {
    return Fmt("%.3f Mbit/s", static_cast<double>(bps) * 8.0 / 1e6);
}

// -1 是 SLikeNet「尚无样本」的约定值，直接打 "-1 ms" 会被误读成负延迟。
std::string RttMs(int ms) {
    return ms < 0 ? std::string("--") : std::to_string(ms);
}

std::string JsonEscape(const std::string& s) {
    std::string o;
    o.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
        case '"':  o += "\\\""; break;
        case '\\': o += "\\\\"; break;
        case '\n': o += "\\n";  break;
        case '\r': o += "\\r";  break;
        case '\t': o += "\\t";  break;
        default:
            if (c < 0x20) {
                o += Fmt("\\u%04x", static_cast<unsigned>(c));
            } else {
                o += static_cast<char>(c);
            }
            break;
        }
    }
    return o;
}

const char* Bool(bool v) { return v ? "true" : "false"; }

}  // namespace

const char* PlatformName() {
#if defined(__ANDROID__)
    // Termux 也是 Android/linux，但排查跨平台差异时需要一眼分清。
    return "Termux(Android)";
#elif defined(_WIN32)
    return "Windows";
#else
    return "Linux";
#endif
}

std::string LocalTimestamp() {
    std::time_t t = std::time(nullptr);
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    return Fmt("%04d-%02d-%02d %02d:%02d:%02d",
               tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
               tm.tm_hour, tm.tm_min, tm.tm_sec);
}

std::string FormatText(const Report& r) {
    const Sample& s = r.sample;
    std::string out;
    out.reserve(1024);

    out += "=== 网络链路检查（本客户端 <-> 游戏服务端）===\n";
    out += Fmt("平台      : %s\n", r.platform.c_str());
    out += Fmt("时间      : %s\n", LocalTimestamp().c_str());
    out += Fmt("状态      : %s\n", r.state.c_str());
    if (!r.target.empty()) out += "服务端    : " + r.target + "\n";
    if (!r.error.empty())  out += "错误      : " + r.error + "\n";

    if (!s.connected) {
        out += "说明      : 尚未连接（或已断开），链路指标不可用。\n";
        return out;
    }

    out += Fmt("会话时长  : %.1f s\n", s.uptimeSec);
    out += "往返延迟  : 最近 " + RttMs(s.rttLastMs) + " ms / 平均 " + RttMs(s.rttAvgMs)
         + " ms / 最低 " + RttMs(s.rttLowestMs) + " ms\n";
    out += Fmt("丢包率    : 最近 %.2f %% / 累计 %.2f %%\n",
               s.lossLastSecond * 100.0, s.lossTotal * 100.0);

    // 速率给两行口径：载荷（对端真正收到/发出的应用数据）与线路（含协议开销）。
    // 两者差额就是分片头/ACK/序号等开销，排查「流量对不上」时用得上。
    out += "下行速率  : " + HumanRate(s.downPayloadBps) + "  (" + MbitRate(s.downPayloadBps) + ")\n";
    out += "上行速率  : " + HumanRate(s.upPayloadBps) + "  (" + MbitRate(s.upPayloadBps) + ")\n";
    out += "下行线路  : " + HumanRate(s.downWireBps) + "\n";
    out += "上行线路  : " + HumanRate(s.upWireBps) + "\n";
    out += "重传      : " + HumanRate(s.resentBps) + "\n";

    out += "发送积压  : " + HumanBytes(s.bytesInSendBuffer)
         + "  (重发缓冲 " + HumanBytes(static_cast<double>(s.bytesInResendBuffer))
         + " / " + std::to_string(s.messagesInResendBuffer) + " 条)\n";
    out += "本地队列  : " + HumanBytes(static_cast<double>(s.localQueuedBytes))
         + " / " + std::to_string(s.localQueuedSegments) + " 段"
         + "  (写入超时 " + std::to_string(s.localBackpressureTimeouts) + " 次)\n";

    if (s.limitedByCongestionControl) {
        out += "限速      : 拥塞控制生效，上限 " + HumanRate(s.bpsLimitByCongestionControl) + "\n";
    } else if (s.limitedByOutgoingBandwidthLimit) {
        out += "限速      : 出站带宽上限 " + HumanRate(s.bpsLimitByOutgoingBandwidthLimit) + "\n";
    } else {
        out += "限速      : 无\n";
    }

    out += Fmt("收发包    : 上行 %llu / 下行 %llu\n",
               static_cast<unsigned long long>(s.packetsSent),
               static_cast<unsigned long long>(s.packetsReceived));
    return out;
}

std::string FormatJson(const Report& r) {
    const Sample& s = r.sample;
    std::string o;
    o.reserve(1024);

    o += "{";
    o += "\"ok\":" + std::string(Bool(r.ok));
    o += ",\"platform\":\"" + JsonEscape(r.platform) + "\"";
    o += ",\"timestamp\":\"" + JsonEscape(LocalTimestamp()) + "\"";
    o += ",\"state\":\"" + JsonEscape(r.state) + "\"";
    o += ",\"target\":\"" + JsonEscape(r.target) + "\"";
    o += ",\"error\":\"" + JsonEscape(r.error) + "\"";

    o += ",\"connected\":" + std::string(Bool(s.connected));
    o += ",\"uptime_sec\":" + Fmt("%.3f", s.uptimeSec);

    o += ",\"latency\":{";
    o += "\"last_ms\":" + std::to_string(s.rttLastMs);
    o += ",\"avg_ms\":" + std::to_string(s.rttAvgMs);
    o += ",\"lowest_ms\":" + std::to_string(s.rttLowestMs);
    o += "}";

    o += ",\"loss\":{";
    o += "\"last_second_percent\":" + Fmt("%.4f", s.lossLastSecond * 100.0);
    o += ",\"total_percent\":" + Fmt("%.4f", s.lossTotal * 100.0);
    o += "}";

    o += ",\"throughput\":{";
    o += "\"up_payload_bytes_per_sec\":" + std::to_string(s.upPayloadBps);
    o += ",\"down_payload_bytes_per_sec\":" + std::to_string(s.downPayloadBps);
    o += ",\"up_wire_bytes_per_sec\":" + std::to_string(s.upWireBps);
    o += ",\"down_wire_bytes_per_sec\":" + std::to_string(s.downWireBps);
    o += ",\"resent_bytes_per_sec\":" + std::to_string(s.resentBps);
    o += "}";

    o += ",\"send_buffer\":{";
    o += "\"bytes\":" + Fmt("%.0f", s.bytesInSendBuffer);
    o += ",\"resend_bytes\":" + std::to_string(s.bytesInResendBuffer);
    o += ",\"resend_messages\":" + std::to_string(s.messagesInResendBuffer);
    o += ",\"congestion_limited\":" + std::string(Bool(s.limitedByCongestionControl));
    o += ",\"congestion_limit_bytes_per_sec\":" + std::to_string(s.bpsLimitByCongestionControl);
    o += ",\"bandwidth_limited\":" + std::string(Bool(s.limitedByOutgoingBandwidthLimit));
    o += ",\"bandwidth_limit_bytes_per_sec\":" + std::to_string(s.bpsLimitByOutgoingBandwidthLimit);
    o += "}";

    o += ",\"local_queue\":{";
    o += "\"bytes\":" + std::to_string(s.localQueuedBytes);
    o += ",\"segments\":" + std::to_string(s.localQueuedSegments);
    o += ",\"backpressure_timeouts\":" + std::to_string(s.localBackpressureTimeouts);
    o += "}";

    o += ",\"packets\":{";
    o += "\"sent\":" + std::to_string(s.packetsSent);
    o += ",\"received\":" + std::to_string(s.packetsReceived);
    o += "}";

    o += "}";
    return o;
}

}  // namespace linkstats
