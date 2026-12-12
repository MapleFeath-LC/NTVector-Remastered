// SetHealth(42) / UpdatePlayerGameType(151) / TickSync(23) 解析对照实验。
//
// 目的：证明 Packets/ClientStatePackets.h 的解析
//   ① 与外部契约（FFM set_health.go / update_player_game_type.go）逐字段一致；
//   ② 与**独立参考编码器**（本文件内手写，不调用被测代码）逐值吻合；
//   ③ 对截断输入**必须**判失败（而不是把 0 当成合法值收下）；
//   ④ 不是恒真测试 —— 每个正向用例都配一个「若按错误口径解则结果必须不同」的反例。
//
// 编译运行（本机 g++ 13.2.0，MinGW）：
//   "/d/sbp/c/bin/g++" -std=c++20 -I application tools/client_state_parse_test.cpp \
//       -o /tmp/client_state_parse_test.exe && /tmp/client_state_parse_test.exe
#include "ClientStatePackets.h"
#include <cstdio>
#include <cstring>
#include <vector>

static int g_fail = 0;
static void check(bool ok, const char* what) {
    printf("  [%s] %s\n", ok ? " OK " : "FAIL", what);
    if (!ok) g_fail++;
}

// ---------------- 独立参考编码器（不调用被测代码） ----------------

static void put_varuint(std::vector<uint8_t>& v, uint64_t x) {
    while (true) {
        const uint8_t b = static_cast<uint8_t>(x & 0x7F);
        x >>= 7;
        if (x) v.push_back(static_cast<uint8_t>(b | 0x80));
        else { v.push_back(b); break; }
    }
}
static void put_zigzag32(std::vector<uint8_t>& v, int32_t x) {
    put_varuint(v, static_cast<uint64_t>(static_cast<uint32_t>((x << 1) ^ (x >> 31))));
}
static void put_zigzag64(std::vector<uint8_t>& v, int64_t x) {
    put_varuint(v, (static_cast<uint64_t>(x) << 1) ^ static_cast<uint64_t>(x >> 63));
}
static void put_i64le(std::vector<uint8_t>& v, int64_t x) {
    const uint64_t u = static_cast<uint64_t>(x);
    for (int i = 0; i < 8; i++) v.push_back(static_cast<uint8_t>((u >> (i * 8)) & 0xFF));
}

// 参考解码器：纯 LEB128（**不**解 zigzag）。用于反例 —— 证明「按错误口径解」结果不同。
static uint64_t read_varuint_raw(const std::vector<uint8_t>& v, size_t& off) {
    uint64_t r = 0; int sh = 0;
    while (off < v.size()) {
        const uint8_t b = v[off++];
        r |= static_cast<uint64_t>(b & 0x7F) << sh;
        if (!(b & 0x80)) break;
        sh += 7;
    }
    return r;
}

int main() {
    // ================= SetHealth(42) =================
    printf("-- SetHealth(42) --\n");
    {
        const int32_t samples[] = { -300, -1, 0, 1, 7, 20, 127, 128, 100000, -2147483647 - 1 };
        bool all_ok = true;
        for (int32_t h : samples) {
            std::vector<uint8_t> w;
            put_zigzag32(w, h);
            ClientState::SetHealth out;
            if (!ClientState::ParseSetHealth(w, out) || out.Health != h) all_ok = false;
        }
        check(all_ok, "10 个样本的 zigzag 往返全部一致（参考编码 -> 被测解析）");
    }
    {
        // 反例：同一批字节按**纯 varuint** 解出的值必须与 zigzag 解不同（否则解析没在做 zigzag）
        std::vector<uint8_t> w; put_zigzag32(w, -1);      // 线上 0x01
        size_t off = 0;
        const uint64_t raw = read_varuint_raw(w, off);
        ClientState::SetHealth out;
        const bool ok = ClientState::ParseSetHealth(w, out);
        check(ok && raw == 1 && out.Health == -1,
              "反例：zigzag(-1) 线上为 1，按纯 varuint 解得 1 != -1（证明确实解了 zigzag）");
    }
    {
        std::vector<uint8_t> empty;
        ClientState::SetHealth out;
        check(!ClientState::ParseSetHealth(empty, out), "空载荷必须判失败（不得把 EOF 当 Health=0）");
    }

    // ================= UpdatePlayerGameType(151) =================
    printf("-- UpdatePlayerGameType(151) --\n");
    {
        struct Case { int32_t gt; int64_t uid; uint64_t tick; };
        const Case cases[] = {
            {  1, 1234567890123LL, 999 },
            { -3, -1LL,            0 },
            {  0, 0,               18446744073709551615ULL },  // tick = UINT64_MAX
            {  2, -9223372036854775807LL - 1, 42 },            // uid = INT64_MIN
        };
        bool all_ok = true;
        for (const auto& c : cases) {
            std::vector<uint8_t> w;
            put_zigzag32(w, c.gt);
            put_zigzag64(w, c.uid);
            put_varuint(w, c.tick);
            ClientState::UpdatePlayerGameType out;
            if (!ClientState::ParseUpdatePlayerGameType(w, out)) { all_ok = false; continue; }
            if (out.GameType != c.gt || out.PlayerUniqueID != c.uid || out.Tick != c.tick) all_ok = false;
        }
        check(all_ok, "4 组（含 INT64_MIN / UINT64_MAX 边界）三字段全部吻合");
    }
    {
        // tick 是 **varuint64**（非 zigzag）：若按 zigzag 解，UINT64_MAX 会变成 -1
        std::vector<uint8_t> w;
        put_zigzag32(w, 1); put_zigzag64(w, 5); put_varuint(w, 0xFFFFFFFFFFFFFFFFULL);
        ClientState::UpdatePlayerGameType out;
        const bool ok = ClientState::ParseUpdatePlayerGameType(w, out);
        check(ok && out.Tick == 0xFFFFFFFFFFFFFFFFULL,
              "反例：Tick 按 varuint64 解，UINT64_MAX 不得变成 -1");
    }
    {
        std::vector<uint8_t> w; put_zigzag32(w, 1);                 // 只有 GameType
        ClientState::UpdatePlayerGameType out;
        check(!ClientState::ParseUpdatePlayerGameType(w, out), "缺 PlayerUniqueID 必须判失败");

        std::vector<uint8_t> w2; put_zigzag32(w2, 1); put_zigzag64(w2, 9);   // 缺 Tick
        ClientState::UpdatePlayerGameType out2;
        check(!ClientState::ParseUpdatePlayerGameType(w2, out2), "缺 Tick 必须判失败");

        std::vector<uint8_t> w3;
        ClientState::UpdatePlayerGameType out3;
        check(!ClientState::ParseUpdatePlayerGameType(w3, out3), "空载荷必须判失败");
    }

    // ================= TickSync(23) =================
    printf("-- TickSync(23) --\n");
    {
        const int64_t a = 123456789, b = -987654321;
        std::vector<uint8_t> w;
        put_i64le(w, a); put_i64le(w, b);
        ClientState::TickSync out;
        check(w.size() == 16 && ClientState::ParseTickSync(w, out) &&
              out.ClientRequestTick == a && out.ServerReceptionTick == b,
              "16 字节定长（负值也吻合）");
    }
    {
        std::vector<uint8_t> w;
        put_i64le(w, 1);
        ClientState::TickSync out;
        check(w.size() == 8 && !ClientState::ParseTickSync(w, out),
              "8 字节（缺第二个字段）必须判失败 —— 定长字段不得按 varint 宽容解析");
    }
    {
        std::vector<uint8_t> w;
        put_i64le(w, 11); put_i64le(w, 22); w.push_back(0xAB);   // 多 1 字节
        ClientState::TickSync out;
        check(ClientState::ParseTickSync(w, out) &&
              out.ClientRequestTick == 11 && out.ServerReceptionTick == 22,
              "17 字节（含多余尾字节）仍取前 16 字节 —— 定长字段的前向兼容");
    }
    {
        std::vector<uint8_t> empty;
        ClientState::TickSync out;
        check(!ClientState::ParseTickSync(empty, out), "空载荷必须判失败");
    }
    {
        // 反例：把 li64 当 varint 解会得到完全不同的值。
        // 注意必须凑满 16 字节（第二个字段补 0）—— 否则会先被「定长不足」拦下，
        // 测的就不是「按 varint 解」这件事了（本用例初版正是这样误判，反例机制当场抓到）。
        std::vector<uint8_t> w;
        put_i64le(w, 300);
        put_i64le(w, 0);
        size_t off = 0;
        const uint64_t raw = read_varuint_raw(w, off);
        ClientState::TickSync out;
        const bool ok = ClientState::ParseTickSync(w, out);
        check(ok && w.size() == 16 && out.ClientRequestTick == 300 && raw == 44,
              "反例：li64(300) 的字节按 varint 解得 44 != 300（证明确实按定长小端读）");
    }

    printf("\n%s  失败 %d 条\n", g_fail ? "FAILED" : "PASSED", g_fail);
    return g_fail ? 1 : 0;
}
