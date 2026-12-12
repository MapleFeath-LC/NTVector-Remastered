#include "Text.h"
#include "Logger.h"
#include "StartupParams.h"   // Params::textTrace（--text-trace，默认关闭）
#include <cstdio>
#include <cstring>
#include <atomic>
#include <mutex>
#include <filesystem>

// 协议号是**配置**（--protocol），不一定是服务器真实所用版本；
// Text 的头部布局在 1.21.130 前后变过，所以入站按实际字节判定（见 ParseText/Deserializ）。
extern unsigned int MinecraftBedrockProtocolVersion;

namespace {
// 每次进程启动重建的文件：跑一次把整份 text_wire.log 回传即可定位布局问题。
std::mutex g_traceMutex;
std::FILE* g_traceFile = nullptr;
bool g_traceOpened = false;
size_t g_traceBytes = 0;
}  // namespace

void TextWireTrace(const std::string& line)
{
    // 默认关闭：连互斥量与文件句柄都不碰（热路径只剩这一次布尔判断）。
    if (!Params::textTrace) return;
    std::lock_guard<std::mutex> lock(g_traceMutex);
    if (!g_traceOpened) {
        g_traceOpened = true;
        // 路径打在日志里，省得不知道文件落在哪个目录（通常是 Program.exe 所在目录）。
        std::string abs = std::filesystem::absolute("text_wire.log").string();
        LOG(LOG_SERVER, "[Text] trace file: ", abs);
        g_traceFile = std::fopen("text_wire.log", "w");
        if (g_traceFile) {
            std::fprintf(g_traceFile, "# Text wire trace (one run per file), protocol=%u\n",
                         MinecraftBedrockProtocolVersion);
        }
    }
    if (!g_traceFile) return;
    std::fputs(line.c_str(), g_traceFile);
    std::fputc('\n', g_traceFile);
    std::fflush(g_traceFile);   // 崩溃/被踢也要保证内容落盘

    // 上限保护：长时间挂机 + 命令方块输出会让这个文件无限增长（磁盘写满会连带
    // 影响日志与游戏存档）。到 4 MiB 就封口，只留一句说明。
    g_traceBytes += line.size() + 1;
    if (g_traceBytes > (4u << 20)) {
        std::fputs("# trace capped at 4 MiB (restart to start a fresh file)\n", g_traceFile);
        std::fflush(g_traceFile);
        std::fclose(g_traceFile);
        g_traceFile = nullptr;
    }
}

namespace {
// 文本字段长度上限。协议里的长度前缀来自不可信的服务端数据，不设上限时
// 一个畸形包声称 0xFFFFFFFF 字节就会诱发一次超大分配。
constexpr uint32_t kMaxTextFieldLen = 1 << 20;   // 1 MiB

// 1.21.130 / protocol 898：Text 改成 needs_translation -> category -> 容器 -> type。
constexpr unsigned int ProtocolV121130 = 898;

// 898 的 category：chat/whisper/announcement = authored(1)；
// translation/popup/jukebox = parameters(2)；其余 = message_only(0)。
unsigned char CategoryForType(unsigned char t)
{
    if (t == 1 || t == 7 || t == 8) return 1;
    if (t == 2 || t == 3 || t == 4) return 2;
    return 0;
}

// 898 的容器里放的是**标签名**（不是正文）。线上实测（text_wire.log 的 rx 原文）：
//   needs=0, category=1, ["chat","whisper","announcement"], type=1, source, message, ...
// 正文在 type 分支里，容器只声明「这一组里有哪些标签」。写正文进去会被服务端
// 当成未知标签 → bad_packet。
const char* const kTagsMessageOnly[6] = {
    "raw", "tip", "system_message", "text_object_whisper", "text_object_announcement", "text_object"
};
const char* const kTagsAuthored[3]   = { "chat", "whisper", "announcement" };
const char* const kTagsParameters[3] = { "translate", "popup", "jukebox_popup" };

const char* const* TagsForCategory(unsigned char cat)
{
    if (cat == 1) return kTagsAuthored;
    if (cat == 2) return kTagsParameters;
    return kTagsMessageOnly;
}

// 安全读取「长度前缀 + 字节」字段。
// BinaryReader::Read() 在两种情况下返回 nullptr：size == 0，或读取范围越过缓冲区末端。
// 后者直接交给 std::string(const char*, size_t) 就是一次空指针解引用 —— 畸形/截断包
// 即可崩掉整个进程。这里统一退化为空串。
std::string readLengthPrefixed(BinaryReader& br, uint32_t len) {
    if (len == 0 || len > kMaxTextFieldLen) {
        return std::string();
    }
    const void* p = br.Read(len);
    if (!p) {
        return std::string();
    }
    return std::string(static_cast<const char*>(p), len);
}

// 线上实际使用的 Text 线格式。入站按「能否恰好读完」判定，作为**诊断与出站首选证据**：
// 同一连接内服务端收发同构，所以入站实测过的布局比 --protocol 的配置值更可信。
enum class TextSchema { Unknown, Legacy860, Modern898 };

std::atomic<TextSchema> g_schema{ TextSchema::Unknown };

// ---- 出站布局（A4）----------------------------------------------------------
// 旧实现把出站布局绑在入站探测上：还没收到入站 Text 时只能猜协议号，猜错就是首条
// 消息 reason=90。现在显式化，三级优先级：
//   ① g_outboundOverride（bad_packet 之后的失败回退）② g_schema（入站实测布局）
//   ③ 协议号常量（无入站证据时按部署配置判定，不等探测）；来源写进 TextWireTrace。
// 出站判定被 Serializ（Python 线程）与 Deserializ（收包线程）同时读写，故全部原子。
std::atomic<TextSchema> g_outboundOverride{ TextSchema::Unknown };
// 本会话是否已发出过 Text（bad_packet 回退只对「发过消息」的会话有意义）
std::atomic<bool> g_textSentSinceInbound{ false };

TextSchema ResolveOutboundSchema(const char** sourceOut)
{
    const TextSchema forced = g_outboundOverride.load(std::memory_order_acquire);
    if (forced != TextSchema::Unknown) {
        *sourceOut = "failover";
        return forced;
    }
    const TextSchema inbound = g_schema.load(std::memory_order_acquire);
    if (inbound != TextSchema::Unknown) {
        *sourceOut = "inbound";
        return inbound;
    }
    *sourceOut = "protocol";
    return MinecraftBedrockProtocolVersion >= ProtocolV121130 ? TextSchema::Modern898
                                                             : TextSchema::Legacy860;
}

const char* SchemaName(TextSchema s) {
    switch (s) {
        case TextSchema::Modern898: return "898(new)";
        case TextSchema::Legacy860: return "860(legacy)";
        default: return "unknown";
    }
}

struct ParsedText {
    uint8_t type = 0;
    uint8_t category = 0;
    bool needsTranslation = false;
    bool hasFiltered = false;
    std::string sourceName;
    std::string message;
    std::string xuid;
    std::string platformChatId;
    std::string filteredMessage;
    std::string objectData;      // 860 网易 OBJECT(9) 的第一个字段
    std::string objectPayload;   // 860 网易 OBJECT(9) 的第二个字段
    std::vector<std::string> parameters;
    std::vector<std::string> categoryTexts;
    std::vector<std::string> neteaseTail;   // 898 尾部：网易扩展数组原样内容
    int remainingAfter = 0;      // 解析后剩余字节：0 = 与布局完全吻合
    bool headerOk = true;        // 头部自洽（category/容器条数/type 取值）
};

ParsedText ParseText(const std::vector<unsigned char>& pack, bool newSchema)
{
    ParsedText out;
    BinaryReader br(pack.data(), pack.size(), BinaryReader::borrow);

    // 头部两套布局：
    //   860 及更早: type(u8) + needs_translation(bool) + ...
    //   898        : needs_translation(bool) + category(u8) + 容器串 + type(u8) + ...
    if (newSchema) {
        out.needsTranslation = (br.ReadUInt8() != 0);
        out.category = br.ReadUInt8();
        const int slotCount = (out.category == 0) ? 6 : 3;
        int readCount = 0;
        for (int i = 0; i < slotCount && br.remaining() > 0; ++i) {
            out.categoryTexts.push_back(readLengthPrefixed(br, br.ReadVarUInt()));
            ++readCount;
        }
        // 容器少读一条就说明头部对不上（例如把 860 的包当 898 解）。
        if (readCount < slotCount || out.category > 2) out.headerOk = false;
        out.type = br.ReadUInt8();
        if (out.type > 11) out.headerOk = false;
    } else {
        out.type = br.ReadUInt8();
        out.needsTranslation = (br.ReadUInt8() != 0);
        if (out.type > 11) out.headerOk = false;
    }

    // type switch —— 两套 schema 只在 9/10 上不同：
    //   860：9 = 网易 OBJECT（长度前缀 str + 长度前缀 bytes），10 = COMMAND（message + parameters）
    //   898：9/10/11 = json_whisper/json/json_announcement，都只有 message
    if (out.type == 1 || out.type == 7 || out.type == 8) {
        out.sourceName = readLengthPrefixed(br, br.ReadVarUInt());
        out.message    = readLengthPrefixed(br, br.ReadVarUInt());
    } else if (out.type == 2 || out.type == 3 || out.type == 4 || (out.type == 10 && !newSchema)) {
        out.message = readLengthPrefixed(br, br.ReadVarUInt());
        const uint32_t paramCount = br.ReadVarUInt();
        for (uint32_t i = 0; i < paramCount; ++i) {
            if (br.remaining() <= 0) break;
            out.parameters.push_back(readLengthPrefixed(br, br.ReadVarUInt()));
        }
    } else if (newSchema) {
        out.message = readLengthPrefixed(br, br.ReadVarUInt());
    } else if (out.type == 0 || out.type == 5 || out.type == 6) {
        out.message = readLengthPrefixed(br, br.ReadVarUInt());
    } else if (out.type == 9) {
        br.ReadStringUTF(out.objectData);
        out.objectPayload = readLengthPrefixed(br, br.ReadVarUInt());
    }

    // 898 的容器是标签名列表，**不是**正文：正文只取 type 分支里的 message
    //（实测服务端恒发 ["chat","whisper","announcement"]），故不做兜底。
    // 尾部：860 = xuid / platform_chat_id / filtered_message（按剩余长度条件读）；
    //   898 = 网易扩展数组 / xuid / platform_chat_id / has_filtered_message [+ filtered]。
    // 线上实测 898 的 chat 尾部：["PlayerId","-90194313215","PlayerUid","2872521880"] 00 00 00
    // —— 数组在前、随后三个空串。少写数组，服务端会把后面字节当数组内容读到 bad_packet。
    if (newSchema) {
        const uint32_t extraCount = br.ReadVarUInt();
        if (extraCount <= 16) {
            for (uint32_t i = 0; i < extraCount; ++i) {
                if (br.remaining() <= 0) break;
                out.neteaseTail.push_back(readLengthPrefixed(br, br.ReadVarUInt()));
            }
        }
        if (br.remaining() > 0) out.xuid             = readLengthPrefixed(br, br.ReadVarUInt());
        if (br.remaining() > 0) out.platformChatId   = readLengthPrefixed(br, br.ReadVarUInt());
        if (br.remaining() > 0) {
            out.hasFiltered = (br.ReadUInt8() != 0);
            if (out.hasFiltered && br.remaining() > 0) {
                out.filteredMessage = readLengthPrefixed(br, br.ReadVarUInt());
            }
        }
    } else {
        if (br.remaining() > 0) out.xuid           = readLengthPrefixed(br, br.ReadVarUInt());
        if (br.remaining() > 0) out.platformChatId = readLengthPrefixed(br, br.ReadVarUInt());
        if (br.remaining() > 0) out.filteredMessage = readLengthPrefixed(br, br.ReadVarUInt());
    }

    out.remainingAfter = static_cast<int>(br.remaining());
    return out;
}

std::string ToHex(const std::vector<unsigned char>& data, size_t maxBytes)
{
    std::string result;
    const size_t n = data.size() < maxBytes ? data.size() : maxBytes;
    result.reserve(n * 3 + 8);
    char buf[4];
    for (size_t i = 0; i < n; ++i) {
        snprintf(buf, sizeof(buf), "%02x", data[i]);
        if (i) result.push_back(' ');
        result += buf;
    }
    if (data.size() > n) result += " ...";
    return result;
}
}  // namespace

// 供其它包（CommandRequest/CommandOutput 等）在 --text-trace 下复用同一套 hex 格式。
std::string TextWireHex(const std::vector<unsigned char>& data, size_t maxBytes)
{
    return ToHex(data, maxBytes);
}

bool TextNotifyDisconnectReason(unsigned char reason)
{
    // 90 = bad_packet：服务端按它自己的布局读我方出站 Text 时越界/字段对不上。
    // 只有「本会话确实发过 Text、且之后还没收到过可信入站 Text」才归因到布局 ——
    // 避免把别的坏包（比如命令/容器）造成的 90 算到 Text 头上。
    constexpr unsigned char kDisconnectReasonBadPacket = 90;
    if (reason != kDisconnectReasonBadPacket) return false;
    if (!g_textSentSinceInbound.load(std::memory_order_acquire)) return false;

    const char* source = "protocol";
    const TextSchema current = ResolveOutboundSchema(&source);
    const TextSchema next = (current == TextSchema::Modern898) ? TextSchema::Legacy860
                                                               : TextSchema::Modern898;
    g_outboundOverride.store(next, std::memory_order_release);
    g_textSentSinceInbound.store(false, std::memory_order_release);   // 只回退一次，避免来回震荡

    LOG(LOG_WARN, "[Text] bad_packet after outbound Text (schema=", SchemaName(current),
        ", source=", source, ") -> failover to ", SchemaName(next),
        "; the next send uses it (cleared by the next clean inbound Text)");
    TextWireTrace("[failover] bad_packet reason=90 from=" + std::string(SchemaName(current)) +
                  " source=" + source + " to=" + SchemaName(next));
    return true;
}

uint32_t Text::ID() const
{
    return IDText;
}

void Text::Deserializ(const std::vector<unsigned char>& pack)
{
    if (pack.empty() || pack.data() == nullptr) {
        return;   // 空包/坏指针：不解析、也不参与布局判定
    }

    // --text-trace 关闭时（默认）：不拼 hex、不打日志、不碰文件。
    // 原始字节只记前几条与每 100 条一次（命令方块输出的 whisper 很频繁，
    // 全量打印会把日志刷满）；排障时看前 3 条就够判断布局。
    static int rxCount = 0;
    const bool logThis = Params::textTrace
                      && (++rxCount <= 3 || rxCount % 100 == 0);
    if (logThis) {
        const std::string rxLine = "[rx #" + std::to_string(rxCount) + "] size=" +
                                   std::to_string(pack.size()) + " hex=" + ToHex(pack, 512);
        LOG(LOG_SERVER, "[Text] ", rxLine);
        TextWireTrace(rxLine);
    }

    // 已判定过布局就直接用它主解析：协议号与服务端版本不一致时
    //（--protocol 与服务器版本不符）可避免每包都白白多解析一遍。
    const bool configModern = MinecraftBedrockProtocolVersion >= ProtocolV121130;
    const TextSchema knownSchema = g_schema.load(std::memory_order_acquire);
    const bool primaryModern = (knownSchema == TextSchema::Modern898) ? true
                             : (knownSchema == TextSchema::Legacy860) ? false
                             : configModern;
    ParsedText parsed = ParseText(pack, primaryModern);
    TextSchema schema = primaryModern ? TextSchema::Modern898 : TextSchema::Legacy860;

    // 只有「恰好读完整帧 + 头部自洽」才算一次可信解析：
    // 不干净时才试另一套，避免把截断包/未知尾字段误判成另一种布局。
    bool clean = (parsed.remainingAfter == 0 && parsed.headerOk);
    if (!clean) {
        ParsedText alt = ParseText(pack, !primaryModern);
        if (alt.remainingAfter == 0 && alt.headerOk) {
            parsed = std::move(alt);
            schema = primaryModern ? TextSchema::Legacy860 : TextSchema::Modern898;
            clean = true;
        }
    }

    // 判定只在可信解析时更新：否则一个畸形包会把后续出站布局带偏（发出去的包全错）。
    if (clean) {
        // A4：可信入站解析 = 「服务端实际布局」的直接证据。以此为准，并清掉 bad_packet
        // 留下的失败回退（那是对上一次连接/上一次布局的结论，不该跨证据继续生效）。
        if (g_outboundOverride.load(std::memory_order_acquire) != TextSchema::Unknown) {
            LOG(LOG_WARN, "[Text] failover layout cleared: inbound parse proved ",
                SchemaName(schema));
            TextWireTrace("[failover] cleared by inbound " + std::string(SchemaName(schema)));
            g_outboundOverride.store(TextSchema::Unknown, std::memory_order_release);
        }
        g_textSentSinceInbound.store(false, std::memory_order_release);   // 已有入站证据，之后若被踢要按新证据归因
        if (g_schema.load(std::memory_order_acquire) != schema) {
            g_schema.store(schema, std::memory_order_release);
            // 每次连接最多一条：这是「本次用的是哪套文本布局」的正常信息，
            // 不是异常 —— 降到 SERVER 级，别在进服日志里占 WARN。
            LOG(LOG_SERVER, "[Text] wire schema = ", SchemaName(schema),
                " (protocol=", MinecraftBedrockProtocolVersion,
                ", remaining=", parsed.remainingAfter, ")");
            if (Params::textTrace) {
                TextWireTrace("[schema] " + std::string(SchemaName(schema)) +
                              " protocol=" + std::to_string(MinecraftBedrockProtocolVersion) +
                              " remaining=" + std::to_string(parsed.remainingAfter));
            }
        }
    }

    // 解析后仍未消费的尾部字节：这是「服务端期待哪些尾部扩展」的直接证据
    //（服务器发来的 chat 包在 xuid/platform/has_filtered 之后还有一段）。
    if (logThis && parsed.remainingAfter > 0) {
        const size_t offset = pack.size() - static_cast<size_t>(parsed.remainingAfter);
        std::vector<unsigned char> tail(pack.begin() + offset, pack.end());
        const std::string leftLine = "[rx-leftover] offset=" + std::to_string(offset) +
                                     " len=" + std::to_string(tail.size()) +
                                     " hex=" + ToHex(tail, 256);
        LOG(LOG_WARN, "[Text] ", leftLine);
        TextWireTrace(leftLine);
    }

    type              = parsed.type;
    category          = parsed.category;
    needs_translation = parsed.needsTranslation;
    has_filtered_message = parsed.hasFiltered;
    source_name       = std::move(parsed.sourceName);
    message           = std::move(parsed.message);
    xuid              = std::move(parsed.xuid);
    platform_chat_id  = std::move(parsed.platformChatId);
    filtered_message  = std::move(parsed.filteredMessage);
    parameters        = std::move(parsed.parameters);
    category_texts    = std::move(parsed.categoryTexts);

    // 既有消费字段映射（on_text 3 参 / NeoPushChatTyped 的签名与语义都不变）：
    //   _data <- source_name    _data2 <- message
    //   PlayerID <- platform_chat_id    SysMsg <- filtered_message
    // 860 的网易 OBJECT(9) 两个字段由 objectData/objectPayload 直接给出。
    // 这里只赋值一次（不做二次拷贝）：_data/_data2 直接复用上面已落位的成员。
    if (schema == TextSchema::Legacy860 && type == 9) {
        _data  = std::move(parsed.objectData);
        _data2 = std::move(parsed.objectPayload);
    } else {
        _data  = source_name;
        _data2 = message;
    }
    PlayerID = platform_chat_id;
    SysMsg   = filtered_message;
}

std::vector<unsigned char> Text::Serializ()
{
    // A4：出站布局显式判定（三级优先级见 ResolveOutboundSchema），不再「等入站探测」。
    const char* schemaSource = "protocol";
    const TextSchema outSchema = ResolveOutboundSchema(&schemaSource);
    const bool modern = (outSchema == TextSchema::Modern898);
    // 记「本会话发过 Text」：之后若收到 reason=90，才有依据把断线归因到出站布局。
    g_textSentSinceInbound.store(true, std::memory_order_release);

    // ⚠ 旧实现恒定写「type + 0 + _data + _data2 + WriteUInt32(0)」有两个硬错误：
    //   ① type==0(RAW) 协议里**没有** source_name，服务端把 _data 当正文，随后全错位；
    //   ② 尾部 4 个零字节想冒充三个空串，实际多 1 字节。
    //   线上症状：一调 engine.message 就 reason=90 bad_packet。
    BinaryWriter bw(_data.size() + _data2.size() + 160);
    bw.WriteVarUInt32(ID());

    // 统一写「长度前缀 + 字节」：两套布局里同一字段写法一致，避免各处手写前缀时
    // 漏写/写错（这类错误在服务端只表现为 bad_packet，排查成本很高）。
    auto putStr = [&bw](const std::string& s) {
        bw.WriteVarUInt(static_cast<unsigned int>(s.size()));
        if (!s.empty()) bw.Write(s.data(), s.size());
    };
    auto putList = [&](const std::vector<std::string>& list) {
        bw.WriteVarUInt(static_cast<unsigned int>(list.size()));
        for (const std::string& s : list) putStr(s);
    };
    // 标签名是编译期常量，按 C 字符串直接写，省掉每条一次 std::string 构造。
    auto putTag = [&bw](const char* s) {
        const size_t n = std::strlen(s);
        bw.WriteVarUInt(static_cast<unsigned int>(n));
        bw.Write(s, n);
    };
    // type 分支：898 与 860 只在 9/10 上不同，其余（1/7/8、2/3/4、0/5/6）完全一致，
    // 两套布局共用一份实现，避免分支漂移。
    auto putTypeFields = [&]() {
        if (type == 1 || type == 7 || type == 8) {
            putStr(_data);
            putStr(_data2);
        } else if (type == 2 || type == 3 || type == 4 || (!modern && type == 10)) {
            putStr(_data2);
            putList(parameters);
        } else if (!modern && type == 9) {
            // 网易 OBJECT：_data 用常规 UTF 字符串，_data2 用长度前缀字节
            bw.WriteStringUTF(_data);
            putStr(_data2);
        } else {
            putStr(_data2);
        }
    };

    if (modern) {
        // 1.21.130：needs_translation -> category -> 容器(3/6 串) -> type -> 字段
        //           -> xuid / platform_chat_id / has_filtered_message [+ filtered_message]
        bw.WriteUInt8(needs_translation ? 1 : 0);
        const unsigned char cat = (category != 0) ? category : CategoryForType(type);
        bw.WriteUInt8(cat);
        // 容器：写标签名字面量（authored 3 个 / parameters 3 个 / message_only 6 个），
        // 与服务器实际发来的一致。这里放正文会被当成未知标签。
        const int slotCount = (cat == 0) ? 6 : 3;
        const char* const* tags = TagsForCategory(cat);
        for (int i = 0; i < slotCount; ++i) {
            putTag(tags[i]);
        }
        bw.WriteUInt8(type);
        putTypeFields();

        // 网易扩展数组，位置在 xuid **之前**（rx 原文实测）：
        //   ["PlayerId","<账号 id>","PlayerUid","<运行时 uid>"]。
        // 条目由调用方填（engine.message 用本机身份）；为空时至少写 count=0，
        // 保证后面 xuid/platform 的偏移不丢。
        putList(netease_extra);
        putStr(xuid);
        putStr(platform_chat_id);
        // 898 的 filtered_message 是「bool + 可选字符串」，不能恒定写一个字符串。
        const bool hasFiltered = !filtered_message.empty();
        bw.WriteBool(hasFiltered);
        if (hasFiltered) {
            putStr(filtered_message);
        }
    } else {
        // ---- 860 及更早（网易变体）----
        bw.WriteUInt8(type);
        bw.WriteUInt8(needs_translation ? 1 : 0);
        putTypeFields();

        // 尾部三字段（协议里都是普通字符串，空串各占 1 字节长度前缀）。
        putStr(xuid);
        putStr(platform_chat_id);
        putStr(filtered_message);

        // 网易扩展：chat(1) 尾部还有一个字符串数组（FFM SendChat 的 Unknown1 =
        // {"PlayerId", "<runtime id>"}），popup(3) 尾部还有一个字符串。
        if (type == 1) {
            putList(netease_extra);
        } else if (type == 3) {
            putStr(netease_extra_popup);
        }
    }

    std::vector<unsigned char> out = bw.vect();
    if (Params::textTrace) {
        // 出站原文一并记下来：线上排查时「发出去的字节 vs 服务端期望」一眼可比。
        const std::string txLine = "[tx] schema=" + std::string(modern ? "898(new)" : "860(legacy)") +
                                   " schema_source=" + schemaSource +
                                   " type=" + std::to_string(type) +
                                   " category=" + std::to_string(category) +
                                   " hex=" + ToHex(out, 512);
        LOG(LOG_SERVER, "[Text] ", txLine);
        TextWireTrace(txLine);
    }
    return out;
}
