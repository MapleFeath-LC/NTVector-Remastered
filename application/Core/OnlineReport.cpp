#include "OnlineReport.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "httplib.h"
#include "json/json.h"
#include <openssl/md5.h>
// Easy 的成员函数都定义在头文件的类体内（隐式 inline），直接包含头文件即可。
#include "Crypto/EasyUtils.h"
#include "Logger.h"
#include "StartupParams.h"

namespace {

//  端点与节拍
// ⚠ 上报的两台主机与登录用的 Params::AuthServerUrl **不是**同一台：
//   参考启动器把三者分开定义 —— WEB(g79apigatewayobt) / CORE(g79obtapigtcoregray)
//   / AUTH(g79authobt)。登录只走 AUTH，上报必须走 WEB，拿 AuthServerUrl 去拼会打错主机。
// token 刷新走独立的「网关核心灰度」入口。
constexpr const char* kAuthUpdateBaseUrl = "https://g79obtapigtcoregray.minecraft.cn";
constexpr const char* kAuthUpdatePath = "/authentication/update";

// 只保留 token 续期：/get-currency-online 整条上报已下线（见下方 WorkerLoop 的说明）。
// 续期周期沿用 5 分钟，与官方客户端的节奏一致。
constexpr std::chrono::seconds kAuthUpdatePeriod{ 5 * 60 };

// 「正式加入世界」到「首次续期」之间的等待。0 表示立即续期。
//
// 为什么不立即：客户端在收尾包发出后仍有一小段收包/建世界的尾巴，此时抢着去
// 打 HTTPS 会与收包线程争用（curl 初始化 + TLS 握手是毫秒到百毫秒级），
// 而进服最脆弱的正是这几十毫秒。延后到 10 秒后，连接已经完全稳定，
// 续期失败也不会影响进服。
constexpr std::chrono::seconds kAuthUpdateInitialDelay{ 10 };

// 把刷新后的凭据写给启动器（定义在下方，RefreshAuthToken 也要用）。
void PublishCredentials(const std::string& entityId, const std::string& rawToken);

// 上报不能拖住周期：超时取「够用即止」。实测该网关建连+TLS 约 0.3s，
// 这里的上限只为防「DNS 黑洞 / 半开连接」把后台线程永久挂住。
// 传输层失败会在本次调用内再试一次（见 PostSigned），偶发的握手/连接重置
// 不必等到下个周期才恢复。
constexpr int kConnectTimeoutSec = 8;
constexpr int kReadTimeoutSec = 10;
constexpr int kWriteTimeoutSec = 10;
constexpr int kMaxAttempts = 2;

struct ReportState {
    std::thread worker;
    std::mutex mtx;
    std::condition_variable cv;
    bool started = false;
    bool stop = false;
    // 游戏是否已经开始（进服收尾完成）。首轮刷新/上报必须等它置位：
    // 启动器 token 与登录流程共用同一份凭据，进程刚起来就刷新会在登录真正用到
    // 之前把它轮换掉，可能导致登录/进服异常。
    bool gameStarted = false;
    // 线程存活数：Start 在旧线程尚未退出时不会另起一个（Stop 是 detach 收尾）。
    std::atomic<int> alive{ 0 };
};

// ⚠ 进程级静态，**不析构**：Stop() 用 detach 收尾，若对象在退出时析构（销毁 mtx/cv），
//   可能与仍卡在超时里的线程竞争 —— 与 EventWorkerPool 的处理保持一致。
ReportState& State() {
    static ReportState* s = new ReportState();
    return *s;
}

struct PostResult {
    bool transportOk = false;   // 拿到了 HTTP 响应（无论状态码）
    int  status = 0;
    std::string body;
    // 传输层失败原因（httplib::to_string(Error)）：Connection / Read /
    // SSLConnection / ConnectionTimeout … 只写「no response」无法区分是哪种。
    std::string error;
};

// 日志里的响应体：压成一行并截断，避免多行/超大响应把日志行撑爆。
std::string BodyForLog(const std::string& body, size_t maxLen = 512) {
    std::string out;
    out.reserve(std::min(body.size(), maxLen) + 3);
    for (char c : body) {
        if (out.size() >= maxLen) break;
        out.push_back((c == '\r' || c == '\n' || c == '\t') ? ' ' : c);
    }
    if (body.size() > out.size()) out += "...";
    return out;
}

// 打码：刷新响应里带新 token，原样写进日志等于把凭据落到磁盘。
std::string MaskSecret(std::string text, const std::string& secret) {
    if (secret.empty()) return text;
    size_t pos = 0;
    while ((pos = text.find(secret, pos)) != std::string::npos) {
        text.replace(pos, secret.size(), "***");
        pos += 3;
    }
    return text;
}

// 去掉首尾空白：部分网关的 hex 响应带尾随换行，直接 HexToString 会抛异常。
std::string TrimAscii(const std::string& s) {
    size_t begin = 0;
    size_t end = s.size();
    while (begin < end && (unsigned char)s[begin] <= ' ') ++begin;
    while (end > begin && (unsigned char)s[end - 1] <= ' ') --end;
    return s.substr(begin, end - begin);
}

// 本地 token 的存储形态来自启动器，不同来源可能不同：
//   · 16 字节二进制 md5 摘要（start.py: b64(bytes.fromhex(md5_16(token)))）
//   · 32 字符 md5 hex
//   · 原始 token 字符串
// 而动态签名要的永远是「md5(原始 token) 的 32 字符小写 hex」（start.py 里的 tm）。
std::string Md5Digest(const std::string& raw) {
    unsigned char md[MD5_DIGEST_LENGTH];
    MD5(reinterpret_cast<const unsigned char*>(raw.data()), raw.size(), md);
    return std::string(reinterpret_cast<const char*>(md), sizeof(md));
}

bool IsHexString(const std::string& s) {
    for (unsigned char c : s) {
        const bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
        if (!hex) return false;
    }
    return !s.empty();
}

// 16 字节且全是可见 ASCII：说明这更可能是「原始 token」而不是 md5 摘要
//（摘要 16 字节随机，几乎不可能全落在可见字符区）。
bool LooksPrintable(const std::string& s) {
    for (unsigned char c : s) {
        if (c < 0x21 || c > 0x7e) return false;
    }
    return !s.empty();
}

// md5(原始 token) 的 32 字符小写 hex
std::string Md5HexOf(const std::string& raw) {
    std::string hex = Easy::StringToHex(Md5Digest(raw), false);
    for (char& c : hex) {
        if (c >= 'A' && c <= 'F') c = (char)(c - 'A' + 'a');
    }
    return hex;
}

// 把本地 token 归一化成签名要的 32 字符 hex。
// ⚠ 这里必须兼容三种存储形态：之前直接把「16 字节摘要」交给 3 参 ComputeDynamicToken，
//   遇到 32 字符 hex 形态就会被截成前 16 字节再转 hex（签名必错）；
//   形态不对时网关统一回 code=10「请先登录」。
std::string TokenSeedHex() {
    const std::string raw = Params::GetToken();
    if (raw.size() == 32 && IsHexString(raw)) {
        std::string lower = raw;
        for (char& c : lower) {
            if (c >= 'A' && c <= 'F') c = (char)(c - 'A' + 'a');
        }
        return lower;
    }
    if (raw.size() == MD5_DIGEST_LENGTH && !LooksPrintable(raw)) {
        std::string hex = Easy::StringToHex(raw, false);
        for (char& c : hex) {
            if (c >= 'A' && c <= 'F') c = (char)(c - 'A' + 'a');
        }
        return hex;
    }
    return Md5HexOf(raw);   // 原始 token（含 16 字符直接明文传入的情况）：md5 后再 hex
}

bool ParseJson(const std::string& text, Json::Value* root);

// 网关业务码：参考实现把 code != 0 一律当失败（如 10 = 请先登录）。
// 返回 false 表示响应根本不是 JSON 对象 —— 此时只看 HTTP 状态码。
bool ParseGatewayCode(const std::string& body, int* code, std::string* message) {
    Json::Value root;
    const std::string text = TrimAscii(body);
    if (!ParseJson(text, &root) || !root.isObject()) return false;
    *code = root["code"].asInt();
    *message = root["message"].asString();
    return true;
}

// 一次带签名的 POST。encryptBody=true 时请求体走 HttpEncrypt 后转 hex。
// 返回结构里区分「传输层失败」与「非 200」，调用方据此决定日志口径。
PostResult PostSigned(const std::string& baseUrl, const std::string& path,
                      const std::string& plainBody, bool encryptBody)
{
    PostResult r;

    std::string payload = plainBody;
    if (encryptBody) {
        // HttpEncrypt 的入参是非 const 指针（内部会拷贝 + 追加随机填充）。
        std::string input = plainBody;
        std::string encrypted;
        Easy::HttpEncrypt(&encrypted, &input);
        if (encrypted.empty()) {
            return r;   // 加密失败：连传输都不必发起
        }
        payload = Easy::StringToHex(encrypted);
    }

    // 动态签名：对齐参考实现 calc_token() ——
    // 先把本地 token 归一化成 32 字符 md5 hex（start.py 的 tm），再参与拼接；
    // 产物是 16 个 base64 字符 + '1'（共 17 字符）。
    // ⚠ 网关（WEB/CORE）直接把该产物放进 user-token，**不能**再套 StringToHex；
    //   LoginAuth 给 /authentication-v2 用的 hex 包裹只适用于 AUTH 主机。
    // 每次都重新取 token：刷新成功后，后续请求自然用上新 token。
    std::string dynamicToken = Easy::ComputeDynamicToken(TokenSeedHex(), plainBody, path);

    // 传输层偶发失败（握手被重置 / 连接被对端丢弃）在公网很常见：
    // 同一轮内重试一次，成功就不必等到下个周期。每次尝试都用全新的 Client，
    // 不复用可能已被对端半关闭的连接。
    for (int attempt = 1; attempt <= kMaxAttempts; ++attempt) {
        httplib::Client cli(baseUrl);
        cli.enable_server_certificate_verification(false);
        // httplib 的连接/读/写超时默认是**无限**：DNS 黑洞、半开连接会把上报线程
        // 永久挂住（后续所有端点一起停摆），这里必须显式给上限。
        cli.set_connection_timeout(std::chrono::seconds(kConnectTimeoutSec));
        cli.set_read_timeout(std::chrono::seconds(kReadTimeoutSec));
        cli.set_write_timeout(std::chrono::seconds(kWriteTimeoutSec));
        cli.set_tcp_nodelay(true);
        cli.set_follow_location(false);   // 上报接口不应重定向到别的对端

        httplib::Headers headers = {
            { "User-Agent", "libhttpclient/1.0.0.0" },
            { "user-token", dynamicToken },
            { "user-id",    Params::UserID },
        };

        auto res = cli.Post(path, headers, payload, "application/json");
        if (res) {
            r.transportOk = true;
            r.status = res->status;
            r.body = res->body;
            return r;
        }
        // 记录底层原因：只写「no response」分不清 DNS、握手、连接超时还是对端 RST。
        r.error = httplib::to_string(res.error());
        if (attempt < kMaxAttempts) {
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
        }
    }
    return r;   // 两次都失败：transportOk=false，r.error 为最后一次的原因
}

// 失败日志去重：端点不可达时每次周期都打一条 WARN 会刷屏。
// 只在「进入失败态」和「恢复」两个时刻各打一条。
// reason 非空时优先打印它（例如业务码非 0：code=10 message=请先登录）。
void LogTransition(const char* name, bool ok, bool* failing, const PostResult* r,
                   const std::string& reason = std::string()) {
    if (ok) {
        if (*failing) {
            *failing = false;
            LOG(LOG_INFO, "[OnlineReport] ", name, " recovered");
        }
        return;
    }
    if (!*failing) {
        *failing = true;
        if (!reason.empty()) {
            LOG(LOG_WARN, "[OnlineReport] ", name, " failed: ", reason);
        }
        else if (r && !r->transportOk) {
            // 打印底层原因（Connection / Read / SSLConnection / ConnectionTimeout），
            // 否则「no response」这种话对定位毫无帮助。
            LOG(LOG_WARN, "[OnlineReport] ", name, " failed: ",
                r->error.empty() ? std::string("no response") : r->error,
                " (will retry periodically)");
        }
        else if (r) {
            LOG(LOG_WARN, "[OnlineReport] ", name, " failed: HTTP ", r->status,
                r->body.empty() ? std::string() : " body=" + BodyForLog(r->body));
        }
        else {
            LOG(LOG_WARN, "[OnlineReport] ", name, " failed (will retry periodically)");
        }
    }
}

// 一次上报的成功判定：HTTP 200 且（响应不是 JSON 或 code == 0）。
// 参考实现里 code != 0 一律算失败（10 = 请先登录、40 = 处理中…），
// 只看状态码会把「服务端明确拒绝」当成上报成功。
bool ReportSucceeded(const PostResult& r, std::string* reason) {
    if (!r.transportOk || r.status != 200) return false;
    int code = 0;
    std::string message;
    if (!ParseGatewayCode(r.body, &code, &message) || code == 0) return true;
    *reason = "code=" + std::to_string(code) +
              (message.empty() ? std::string() : " message=" + message);
    return false;
}

// /get-currency-online（在线时长/货币统计上报）已整条移除，见 WorkerLoop 的说明。

//  JSON 提取工具

bool ParseJson(const std::string& text, Json::Value* root) {
    Json::CharReaderBuilder builder;
    std::istringstream stream(text);
    std::string errs;
    return Json::parseFromStream(builder, stream, root, &errs);
}

// 从「JSON + 尾部随机填充」里截出对象本体。
// ⚠ HttpDecrypt 只裁掉尾部 0 字节，HttpEncrypt 追加的 16 字节随机填充可能残留
//   （例如 b'{"code":0,...}c8Fk'），直接 Json::parse 会整体失败。
bool ExtractJsonObject(const std::string& raw, std::string* out) {
    const size_t begin = raw.find("{");
    const size_t end = raw.rfind("}");
    if (begin == std::string::npos || end == std::string::npos || end <= begin) {
        return false;
    }
    out->assign(raw, begin, end - begin + 1);
    return true;
}

// 从对象里读 entity 子对象。token 是必须项（刷新失败时不能拿空串覆盖本地）；
// entity_id 允许为空（并非所有环境都下发）。
bool ReadEntity(const Json::Value& obj, std::string* entityId, std::string* token) {
    if (!obj.isObject()) return false;
    const Json::Value& entity = obj["entity"];
    if (!entity.isObject()) return false;
    const std::string t = entity["token"].asString();
    if (t.empty()) return false;
    *token = t;
    *entityId = entity["entity_id"].asString();
    return true;
}

// 兼容两种服务端形态：entity 在根上；或 entity 在 details 里
// （details 既可能是对象，也可能是「装着 JSON 的字符串」）。
// ⚠ 先确认 root 是对象再取子键：jsoncpp 对非对象取 operator[] 会改写/断言。
bool ExtractIdentity(const Json::Value& root, std::string* entityId, std::string* token) {
    if (!root.isObject()) return false;
    if (ReadEntity(root, entityId, token)) return true;
    if (ReadEntity(root["details"], entityId, token)) return true;

    if (root["details"].isString()) {
        std::string text;
        Json::Value details;
        if (ExtractJsonObject(root["details"].asString(), &text) &&
            ParseJson(text, &details) &&
            ReadEntity(details, entityId, token)) {
            return true;
        }
    }
    return false;
}

//  /authentication/update：加密请求体（空明文），5min 一次。
//  解密响应后取 entity_id / token，并刷新本地（Params::SetToken / SetAuthEntityId）。
void RefreshAuthToken() {
    static bool failing = false;

    PostResult r = PostSigned(kAuthUpdateBaseUrl, kAuthUpdatePath, std::string(), true);
    const bool httpOk = r.transportOk && r.status == 200;
    LogTransition("authentication/update", httpOk, &failing, &r);
    if (!httpOk) return;

    // hex → bin（响应可能带尾随空白，参考实现里是 resp.text.strip()）
    std::string bin;
    try {
        bin = Easy::HexToString(TrimAscii(r.body));
    }
    catch (const std::exception& e) {
        LOG(LOG_WARN, "[OnlineReport] authentication/update: response is not valid hex: ", e.what());
        return;
    }

    std::string plain;
    Easy::HttpDecrypt(&plain, &bin);
    if (plain.empty()) {
        LOG(LOG_WARN, "[OnlineReport] authentication/update: response decrypt failed");
        return;
    }

    std::string jsonText;
    if (!ExtractJsonObject(plain, &jsonText)) {
        LOG(LOG_WARN, "[OnlineReport] authentication/update: no JSON object in decrypted response");
        return;
    }

    Json::Value root;
    if (!ParseJson(jsonText, &root)) {
        LOG(LOG_WARN, "[OnlineReport] authentication/update: JSON parse failed");
        return;
    }

    // 业务码：0 = 正常。非 0 时本地保持原 token（不能拿残缺响应覆盖）。
    const bool isObject = root.isObject();
    const int code = isObject ? root["code"].asInt() : -1;
    if (code != 0) {
        // 打码后打印解密体：这里是唯一能看到服务端具体拒绝原因的地方。
        LOG(LOG_WARN, "[OnlineReport] authentication/update: code=", code,
            " message=", isObject ? root["message"].asString() : std::string(),
            " body=", BodyForLog(MaskSecret(jsonText, Params::GetToken())));
        return;
    }

    std::string entityId;
    std::string token;
    if (!ExtractIdentity(root, &entityId, &token)) {
        LOG(LOG_WARN, "[OnlineReport] authentication/update: entity/token missing in response");
        return;
    }

    // 刷新本地 token：响应给的是**原始 token**，必须按本地原有形态存回去
    //（16 字节 md5 摘要 / 32 字符 md5 hex），否则后续签名段就变了。
    const std::string current = Params::GetToken();
    const bool hexForm = current.size() == 32 && IsHexString(current);
    const std::string stored = hexForm ? Md5HexOf(token) : Md5Digest(token);
    if (stored != current) {
        Params::SetToken(stored);
        LOG(LOG_INFO, "[OnlineReport] local token refreshed (raw len=", token.size(),
            ", stored=", hexForm ? "md5-hex" : "md5-digest", ")");
    }
    if (!entityId.empty() && entityId != Params::GetAuthEntityId()) {
        Params::SetAuthEntityId(entityId);
        // entity_id 是账号级身份，原文不落日志，只留长度便于确认已更新。
        LOG(LOG_INFO, "[OnlineReport] local entity_id updated (", entityId.size(), " bytes)");
    }

    // 成功也打响应体（token 打码）：日志里能看到刷新结果，又不把凭据原样落到磁盘。
    // entity_id 属账号身份，同样不写原文。
    LOG(LOG_INFO, "[OnlineReport] authentication/update ok",
        ", body=", BodyForLog(MaskSecret(jsonText, token)));

    // 回传启动器：原始 token + entity_id。启动器下次启动/调用接口时直接用，
    // 不必再等一次登录拿 token（文件格式见 PublishCredentials）。
    PublishCredentials(entityId.empty() ? Params::GetAuthEntityId() : entityId, token);
}

// 启动/状态提示（定义在下方；线程里也要用到，这里先声明）。
void Announce(const std::string& line);

//  把刷新后的凭据回传给启动器
// 启动器（start.py）与客户端共用同一工作目录，用文件通信（同 tan_lobby.status）。
// 每次 token 刷新成功后写一份 client_auth.json，启动器读它就能拿到**原始 token**，
// 不必等到下次登录。文件里存的是原始 token（不是本地存的 md5 形态）—— 启动器
// 调接口时算签名要的是原始值。
//
// 原子写：先写 .tmp 再 rename，启动器不会读到半截 JSON。
// token 是凭据，绝不写日志（只在上层用 MaskSecret 打码后的响应体里出现）。
void PublishCredentials(const std::string& entityId, const std::string& rawToken) {
    if (rawToken.empty()) {
        return;
    }
    Json::Value root;
    root["user_id"] = Params::UserID;
    root["entity_id"] = entityId;
    root["token"] = rawToken;
    root["updated_at"] = static_cast<Json::Int64>(std::time(nullptr));

    Json::StreamWriterBuilder builder;
    builder["indentation"] = "";
    const std::string text = Json::writeString(builder, root);

    const std::string path = "client_auth.json";
    const std::string tmp = path + ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) {
            LOG(LOG_WARN, "[OnlineReport] 无法写 ", tmp, "，启动器拿不到新 token");
            return;
        }
        out << text;
        out.flush();
        if (!out) {
            LOG(LOG_WARN, "[OnlineReport] 写 ", tmp, " 失败，启动器拿不到新 token");
            return;
        }
    }
    std::error_code ec;
    std::filesystem::rename(tmp, path, ec);
    if (ec) {
        std::error_code ignored;
        std::filesystem::remove(tmp, ignored);
        LOG(LOG_WARN, "[OnlineReport] 重命名 ", path, " 失败: ", ec.message());
        return;
    }
    // 只报事实，不报 token 内容。
    LOG(LOG_INFO, "[OnlineReport] 已把最新 token 写给启动器（", path, "）");
}

//  定时循环
void WorkerLoop() {
    using Clock = std::chrono::steady_clock;
    ReportState& s = State();
    s.alive.fetch_add(1, std::memory_order_acq_rel);

    // 先等「StartGame 包到达」（CallbackManager::onStartGame 触发 NotifyGameStarted），
    // 再做第一次刷新。等待是事件驱动（cv），不轮询、不占 CPU。
    {
        std::unique_lock<std::mutex> lock(s.mtx);
        s.cv.wait(lock, [&s] { return s.stop || s.gameStarted; });
        if (s.stop) {
            s.alive.fetch_sub(1, std::memory_order_acq_rel);
            return;
        }
    }
    // 凭据可能比 StartGame 晚一点点就绪（登录线程与收包线程并发）：
    // 这里最多等 30 秒，而不是「一次判空就把线程收掉」。
    // 线程一旦退出，NotifyGameStarted 的幂等判断会让上报**永远起不来**。
    {
        std::unique_lock<std::mutex> lock(s.mtx);
        const auto deadline = Clock::now() + std::chrono::seconds(30);
        while (!s.stop
               && (Params::GetToken().empty() || Params::UserID.empty())
               && Clock::now() < deadline) {
            s.cv.wait_for(lock, std::chrono::milliseconds(200));
        }
        if (s.stop) {
            s.alive.fetch_sub(1, std::memory_order_acq_rel);
            return;
        }
        if (Params::GetToken().empty() || Params::UserID.empty()) {
            lock.unlock();
            Announce("not reporting: token/user-id empty");
            s.alive.fetch_sub(1, std::memory_order_acq_rel);
            return;
        }
    }
    // 首轮延后 10 秒：进服最脆弱的几十毫秒里不抢占收包线程去打 HTTPS。
    // 等待期间仍响应 stop，断线能立刻退出。
    {
        std::unique_lock<std::mutex> lock(s.mtx);
        if (s.cv.wait_for(lock, kAuthUpdateInitialDelay, [&s] { return s.stop; })) {
            s.alive.fetch_sub(1, std::memory_order_acq_rel);
            return;
        }
    }
    Announce("game started, token refresh begins in 10s");

    // 只做 token 续期。
    //
    // /get-currency-online 已整条移除：它是「在线时长/货币」统计上报，与能不能
    // 继续玩无关，却占着同一台网关、同样 5 分钟一个往返。留着它只会让 5 分钟的
    // 节拍变成两次请求，且其中一次的失败还得单独判重试。
    // 凭证续期是**必须**的（不续期 5 分钟后所有接口都鉴权失败），所以只留它。
    auto nextAuthUpdate = Clock::now();

    while (true) {
        const auto now = Clock::now();
        if (now >= nextAuthUpdate) {
            RefreshAuthToken();
            // 从「本次请求结束」起算，而不是从本轮开始的 now 起算：
            // 首轮请求可能重试十几秒，按 now 起算会把 5 分钟节拍压成几秒。
            nextAuthUpdate = Clock::now() + kAuthUpdatePeriod;
        }
        std::unique_lock<std::mutex> lock(s.mtx);
        if (s.cv.wait_until(lock, nextAuthUpdate, [&s] { return s.stop; })) {
            break;
        }
    }

    s.alive.fetch_sub(1, std::memory_order_acq_rel);
}

// 启动阶段的一行提示：LOG 受 --logger 总开关控制，而启动器默认不传该参数 ——
// 那样「上报有没有开」在日志里完全不可见。这里只在总开关关闭时补一条裸 stdout，
// 保证任何启动方式都能看到一次（且仅一次）状态行。
void Announce(const std::string& line) {
    LOG(LOG_INFO, "[OnlineReport] ", line);
    if (!Params::logger) {
        std::cout << "[OnlineReport] " << line << std::endl;
    }
}

}  // namespace

void OnlineReport::NotifyGameStarted() {
    ReportState& s = State();
    {
        std::lock_guard<std::mutex> lock(s.mtx);
        if (s.gameStarted) return;   // 多次进服/重连只认第一次
        s.gameStarted = true;
    }
    s.cv.notify_all();
}

void OnlineReport::Start() {
    ReportState& s = State();
    std::lock_guard<std::mutex> lock(s.mtx);
    if (s.started || s.alive.load(std::memory_order_acquire) > 0) {
        return;   // 已在运行（或上一次 Stop 的线程还没退干净）
    }
    if (Params::GetToken().empty() || Params::UserID.empty()) {
        Announce("not started: token/user-id empty");
        return;
    }

    s.stop = false;
    s.started = true;
    s.worker = std::thread(WorkerLoop);

    // 进程退出时停表（Stop 幂等；重复注册也只生效一次）。
    static bool atexitRegistered = false;
    if (!atexitRegistered) {
        atexitRegistered = true;
        std::atexit(&OnlineReport::Stop);
    }

    // token_len 用于确认启动器给的是哪种形态（16=二进制摘要 / 32=md5 hex）；
    // 一旦出现 code=10，这一行是判断「签名输入形态是否对」的最快线索。
    Announce(std::string("thread ready, core=") + kAuthUpdateBaseUrl +
        " (token-refresh 5min after a 10s post-spawn delay; currency report removed)"
        ", token_len=" + std::to_string(Params::GetToken().size()));
}

void OnlineReport::Stop() {
    ReportState& s = State();
    std::thread worker;
    {
        std::lock_guard<std::mutex> lock(s.mtx);
        if (!s.started) return;
        s.stop = true;
        s.started = false;
        worker = std::move(s.worker);
    }
    s.cv.notify_all();
    if (worker.joinable()) {
        worker.detach();
    }
}
