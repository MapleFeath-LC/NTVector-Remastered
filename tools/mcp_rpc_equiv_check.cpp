// ============================================================================
//  mcp_rpc_equiv_check —— McpRpcLogic.h 与 Python 真身 `_on_rpc` 的等价对照
// ============================================================================
//  【被测】application/Core/McpRpcLogic.h
//  【参考真身】Launcher/Vector-Android-Launcher/source/init.py 的 `_on_rpc`
//      tools/_gen_mcp_rpc_cases.py 用 AST 从真身**逐字抽取**该函数及其依赖并
//      exec（注入 rotor / setting / engine / utility 桩），期望的线格式字节由
//      真身真实执行产生 —— 无手写期望值。
//
//  对照口径（identity 桩下的**编排等价**）：
//    * 每一帧的字节逐字节比对：覆盖 msgpack 编码（finish 的 raw/fixraw/raw16）、
//      字段替换顺序、hex 大小写、以及 STR/BIN 读侧回退后的重打包选择；
//    * 期望 -1 = 真身未识别该命令 ⇒ 两侧都不得回包（调用方交回 Python）。
//
//  ⚠ 加解密（Easy::decrypt_with_tail / encrypt_with_tail）**不参与**本对照：
//     真身 Python 侧调用的 utility 模块就是这份 C++ 实现的包装，本无第二实现。
//     因此这里两侧都用 identity 桩，只比编排；GetStartType 的密文形态由
//     主工程的 Easy 实现决定，与 Python 侧同源。
//
//  编译运行：bash tools/mcp_rpc_equiv_test.sh
//  退出码：0 = 全部通过；1 = 有 FAIL。
// ============================================================================

#include "Core/McpRpcLogic.h"
#include "Logger.h"     // 仅为给 ZlibCompress.h 里的 LOG 宏提供链接符号（见下方桩）

#include <cstdio>
#include <string>

#include "_mcp_rpc_cases.inc"

// ---------------------------------------------------------------------------
//  Logger / Params 桩
// ---------------------------------------------------------------------------
// McpRpcLogic.h 用到 ZlibCompress::MCPDecompress，而后者内部有 LOG(LOG_NETWORK, ...)
// 展开 —— 独立驱动不链接 Logger.cpp，故在此给出最小定义。
// Params::logger 恒为 false ⇒ LOG 宏第一层就短路，log() / isEnabled() 永不真正执行，
// 桩实例不需要真实可用的成员状态。
Logger::Logger() : enabledCategories_(0), colorEnabled_(false) {}

Logger& Logger::getInstance() {
    static Logger kInstance;
    return kInstance;
}

bool Params::logger = false;

namespace {

// 与 Python 侧 utility 桩同为 identity
std::string Identity(const std::string& in) { return in; }

std::string ToHex(const std::string& s) {
    static const char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(s.size() * 2);
    for (size_t i = 0; i < s.size(); ++i) {
        const unsigned char b = (unsigned char)s[i];
        out.push_back(kHex[b >> 4]);
        out.push_back(kHex[b & 0x0F]);
    }
    return out;
}

// MpValue 类型 -> Python 类型名。用于与真身派生的 exp_uid2id_type 比对：
// 真身 `_EngineStub.trigger(self, name, *args)` 记录的 args[0] 就是**原样交给 handler**
// 的那个对象，其 `type().__name__` 与这里必须一一对应（msgpack 解包出的类型）。
const char* MpValueTypeToPyName(MpValue::Type t) {
    switch (t) {
        case MpValue::NIL:    return "NoneType";
        case MpValue::BOOL:   return "bool";
        case MpValue::INT:    return "int";
        case MpValue::DOUBLE: return "float";
        case MpValue::STR:    return "str";
        case MpValue::BIN:    return "bytes";
        case MpValue::ARRAY:  return "list";
        case MpValue::MAP:    return "dict";
    }
    return "?";
}

}  // namespace

int main() {
    if (kRpcCaseCount < 15) {
        printf("[FAIL] case table too small: %zu\n", kRpcCaseCount);
        return 1;
    }

    // 规模地板：uid2id 形状断言必须有实际覆盖（防「exp_uid2id_type 一列全是空串」的假绿）。
    size_t uid2id_cases = 0;
    for (size_t i = 0; i < kRpcCaseCount; ++i) {
        if (kRpcCases[i].exp_uid2id_type && kRpcCases[i].exp_uid2id_type[0]) ++uid2id_cases;
    }
    if (uid2id_cases < 2) {
        printf("[FAIL] uid2id shape cases too few: %zu (expected >= 2)\n", uid2id_cases);
        return 1;
    }

    int fail = 0;
    for (size_t i = 0; i < kRpcCaseCount; ++i) {
        const RpcCase& c = kRpcCases[i];

        std::string payload;
        if (!McpRpcLogic::Unhexlify(c.payload_hex, payload)) {
            printf("[FAIL] %-34s payload hex decode failed\n", c.name);
            ++fail;
            continue;
        }

        MpValue resp;
        const bool parsed = mp_unpack(payload, resp);

        // uid 字符串 -> 整数（真身 `int(setting.get_uid())`）。用例表里的 uid 都是数字。
        long long uid_int = 0;
        try {
            uid_int = std::stoll(c.uid);
        } catch (...) {
            uid_int = 0;
        }

        McpRpcLogic::RpcPlan plan;   // 默认 NotMine
        if (parsed) {
            plan = McpRpcLogic::PlanFor(resp, c.uid, uid_int, c.player_id, c.engine_version,
                                        c.patch_version, Identity, Identity);
        }

        // 交叉断言：用例表记录的「真身走哪条平台分支」必须与逻辑层的阈值判定一致
        // （阈值 2147483647 在 McpRpcLogic.h 内，此处独立复算）。
        if (c.android_uid != (uid_int > 2147483647LL)) {
            printf("[FAIL] %-34s platform-branch mismatch: table=%d recomputed=%d\n",
                   c.name, c.android_uid ? 1 : 0, (uid_int > 2147483647LL) ? 1 : 0);
            ++fail;
            continue;
        }

        const int exp = c.exp_frames;
        bool ok = true;
        std::string detail;

        if (exp < 0) {
            ok = (!parsed) || (plan.action == McpRpcLogic::RpcAction::NotMine);
            if (!ok) detail = "expected NotMine (no frame), got an identified command";
        } else if (!parsed || plan.action == McpRpcLogic::RpcAction::NotMine) {
            ok = false;
            detail = "expected " + std::to_string(exp) + " frame(s), got NotMine";
        } else if (plan.frame_count != exp) {
            ok = false;
            detail = "frame count mismatch: exp=" + std::to_string(exp) +
                     " got=" + std::to_string(plan.frame_count);
        } else {
            const std::string g0 = (exp >= 1) ? ToHex(plan.frame0) : std::string();
            const std::string g1 = (exp >= 2) ? ToHex(plan.frame1) : std::string();
            if (exp >= 1 && g0 != c.exp0_hex) {
                ok = false;
                detail += "\n        frame0 exp=" + std::string(c.exp0_hex) + "\n        frame0 got=" + g0;
            }
            if (exp >= 2 && g1 != c.exp1_hex) {
                ok = false;
                detail += "\n        frame1 exp=" + std::string(c.exp1_hex) + "\n        frame1 got=" + g1;
            }
        }

        // ---- uid2id 实参形状（期望值由真身真实执行派生）----
        // 真身 `_on_rpc` 对 'c' 命令执行 `engine.trigger("uid2id", resp[1][1])`，该实参
        // **原样**成为 handler 的第 1 个位置参数（见 application/Python/engine.cpp 的
        // trigger_event 参数契约）。c_cmd_map ⇒ dict、c_cmd_scalar ⇒ str —— 两者都不是
        // list/tuple，这正是「trigger_event 不得设 list/tuple 类型门」的载荷证据。
        if (c.exp_uid2id_type && c.exp_uid2id_type[0] != '\0') {
            if (plan.action != McpRpcLogic::RpcAction::Uid2Id || plan.uid2id_arg == nullptr) {
                ok = false;
                detail += "\n        expected uid2id dispatch, got none";
            } else {
                const char* got = MpValueTypeToPyName(plan.uid2id_arg->type);
                if (std::string(got) != c.exp_uid2id_type) {
                    ok = false;
                    detail += "\n        uid2id arg type exp=" + std::string(c.exp_uid2id_type) +
                              " got=" + std::string(got);
                }
            }
        }

        printf("[ %s ] %s\n", ok ? " OK " : "FAIL", c.name);
        if (!ok) {
            ++fail;
            if (!detail.empty()) printf("        %s\n", detail.c_str());
        }
    }

    printf("\n%zu cases, fail=%d\n", kRpcCaseCount, fail);
    if (fail == 0) printf("RESULT: PASS\n");
    return fail ? 1 : 0;
}
