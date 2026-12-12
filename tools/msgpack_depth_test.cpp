// MsgPackReader::skip() 递归深度上限对照实验（崩溃面修复的动态验证）。
//
// 背景：skip() 是递归下降解析，PyRpc(200) 包由服务端下发（不可信）。恶意
// 0x91/0x81 嵌套链每字节加深一层递归 —— 修复前无上限，约 2 万字节即可打爆
// 接收线程 1MB 栈（见 py_tooldelta_ai_resp.h 的 kMaxMsgpackDepth 注释）。
//
// 本实验直接 #include 真身头（同源、不拷贝），验证三件事：
//   1) 合法深度（<= 64 层 0x91）必须照常通过 —— 上限不得误伤；
//   2) 超限深度（65 层起）必须被拒绝；
//   3) 10 万层 0x91 链必须**立即**拒绝且不深递归（修复前此用例直接栈溢出崩溃，
//      即本实验存在的意义）。
//
// 编译运行（任意平台，无 Python 依赖；用 tools/msgpack_depth_test.sh 一条命令）：
//   g++ -std=c++17 -Wall -I application tools/msgpack_depth_test.cpp -o build/msgpack_depth_test
//   ./build/msgpack_depth_test
// 退出码：0 = 全部通过；1 = 有 FAIL。

#include "Python/py_tooldelta_ai_resp.h"   // 纯标准库依赖，无 Python 符号

#include <cstdio>
#include <vector>

static int g_fail = 0;

static void expect(bool cond, const char* name) {
    std::printf("%s %s\n", cond ? "[PASS]" : "[FAIL]", name);
    if (!cond) g_fail++;
}

// L 个 0x91（fixarray(1)）嵌套 + 1 个终结正整数 0x01。
// 第 k 层 0x91 由 skip(k-1) 处理、其子元素由 skip(k) 处理 ⇒ 链上最深调用为 skip(L)。
static bool skip_nested_array(size_t L) {
    std::vector<uint8_t> buf(L, 0x91);
    buf.push_back(0x01);
    MsgPackReader r(buf.data(), buf.size());
    return r.skip();
}

// L 个 0x81（fixmap(1)）嵌套成一条**合法**的 map 链，最深调用为 skip(L)。
//
// ⚠ 这里踩过一个测试自身的 bug，留作教训（2026-10-01）：
//   本函数原先只写 L 个 0x81 + 两个叶字节（0x01 / 0x02），注释还写着
//   「最内层一对 KV」。但 **map 的每个条目要两个值**（K 与 V），而不只是最内层：
//   外层每一层的 V 都排在该层 K 子树**之后**，也必须占用一个字节。
//   原构造在 L>=2 时是**截断流** —— skip() 会在外层取 V 时读到 pos>=len 而返回 false，
//   于是「map L=64 must pass」永远为红，而「map L=65 must be rejected」是**因截断**
//   而非因深度被拒（假绿）。修法 = 叶字节给足 L+1 个：
//       布局 = [0x81]×L + [叶]×(L+1)
//       （最内层 map 的 K/V 两个叶 + 外层 L-1 层各自的 V 叶）
//   并额外加 eof() 自检（见 map_is_well_formed），确保「通过」不是因为流被提前截断。
static std::vector<uint8_t> nested_map_buf(size_t L) {
    std::vector<uint8_t> buf(L, 0x81);
    buf.insert(buf.end(), L + 1, 0x01);
    return buf;
}

// 裸判据：只问 skip() 成不成功（用于「超限必须被拒」）。
static bool skip_nested_map(size_t L) {
    std::vector<uint8_t> buf = nested_map_buf(L);
    MsgPackReader r(buf.data(), buf.size());
    return r.skip();
}

// 强判据：既成功、又**恰好读完整条流**。若这里不成立，说明构造出的不是一条合法链，
// 「拒绝」结论也不可信 —— 这正是上面那个假绿 bug 的抓手。
static bool map_fully_consumed(size_t L) {
    std::vector<uint8_t> buf = nested_map_buf(L);
    MsgPackReader r(buf.data(), buf.size());
    if (!r.skip()) return false;
    return r.eof();
}

// 独立参考实现：**迭代版**（显式栈）msgpack 跳过器，不带深度上限。
// 用途 = 证明给定字节流本身是合法的（能被完整消费）；这样「递归版返回 false」
// 才能归因到深度上限，而不是归因到流被截断。
static bool ref_skip(const std::vector<uint8_t>& b) {
    std::vector<uint32_t> st;          // 未完成的容器：各自还需处理多少个值
    uint32_t need = 1;                 // 当前层级还需处理的值数
    size_t pos = 0;
    while (need > 0) {
        if (pos >= b.size()) return false;
        const uint8_t x = b[pos];
        --need;                        // 本值开始处理
        if ((x & 0xF0) == 0x80) {          // fixmap(n)：n 个条目 = 2n 个值
            ++pos;
            st.push_back(need);
            need = 2u * (x & 0x0F);
        } else if ((x & 0xF0) == 0x90) {   // fixarray(n)
            ++pos;
            st.push_back(need);
            need = (x & 0x0F);
        } else if ((x & 0xE0) == 0xA0) {   // fixstr(n)
            ++pos;
            const size_t n = x & 0x1F;
            if (pos + n > b.size()) return false;
            pos += n;
        } else if (x < 0x80 || x >= 0xE0 || x == 0xC0 || x == 0xC2 || x == 0xC3) {
            ++pos;                         // fixint / nil / false / true
        } else {
            return false;                  // 本参考实现只覆盖本实验用到的类型
        }
        while (need == 0 && !st.empty()) { // 容器结束：回到外层继续
            need = st.back();
            st.pop_back();
        }
    }
    return pos == b.size();
}

int main() {
    std::printf("=== MsgPackReader::skip() 深度上限对照实验（kMaxMsgpackDepth=%u）===\n",
                MsgPackReader::kMaxMsgpackDepth);

    // ---- 1) 合法深度必须通过（上限不得误伤） ----
    expect(skip_nested_array(1),  "array L=1   must pass");
    expect(skip_nested_array(2),  "array L=2   must pass");
    expect(skip_nested_array(10), "array L=10  must pass");
    expect(skip_nested_array(64), "array L=64  must pass（恰在上限内）");
    expect(skip_nested_map(64),   "map   L=64  must pass（恰在上限内）");

    // ---- 1b) 流合法性自检（防「假绿」）：合法嵌套流必须**被恰好读完** ----
    //      这一段是 2026-10-01 修掉的那个测试自身 bug 的抓手：原 map 构造少给了
    //      「外层各层 V」的叶字节，L>=2 就是截断流，于是「L=65 被拒」是假绿。
    expect(map_fully_consumed(1), "map   L=1   fully consumed");
    expect(map_fully_consumed(2), "map   L=2   fully consumed");
    expect(map_fully_consumed(3), "map   L=3   fully consumed");
    expect(map_fully_consumed(64), "map  L=64  fully consumed");
    expect(ref_skip(nested_map_buf(65)),
           "map L=65 的字节流本身合法（独立迭代参考实现可完整消费）");

    // ---- 2) 超限必须拒绝（修复前这两条会「通过」—— 什么都不拒） ----
    expect(!skip_nested_array(65),  "array L=65   must be rejected（恰好超限）");
    expect(!skip_nested_map(65),    "map   L=65   must be rejected（恰好超限）");
    expect(!skip_nested_array(66),  "array L=66   must be rejected");
    expect(!skip_nested_array(100), "array L=100  must be rejected");

    // ---- 3) 防爆栈用例：修复前 10 万层 0x91 一路递归打爆 1MB 栈（本进程直接崩），
    //          修复后第 65 层即返回 false，递归深度被钉死在 65。 ----
    expect(!skip_nested_array(100000),
           "array L=100000 must be rejected WITHOUT deep recursion（防打爆栈）");

    // ---- 4) 健全性：非嵌套值照常解析 ----
    {
        const uint8_t one[] = {0x01};
        MsgPackReader r1(one, sizeof(one));
        expect(r1.skip(), "plain fixint must pass");
        const uint8_t str4[] = {0xA4, 'a', 'b', 'c', 'd'};
        MsgPackReader r2(str4, sizeof(str4));
        expect(r2.skip(), "fixstr(4) must pass");
        const uint8_t nil[] = {0xC0};
        MsgPackReader r3(nil, sizeof(nil));
        expect(r3.skip(), "nil must pass");
    }

    std::printf("=== %s（FAIL=%d）===\n", g_fail ? "有失败项" : "全部通过", g_fail);
    return g_fail ? 1 : 0;
}
