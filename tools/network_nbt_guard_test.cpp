// ============================================================================
// 第 78 轮 B1 修复对照：NetworkNbtReader 的「递归深度上限 + 失败信号」。
//
// 被测对象（工程真身）：application/Packets/NetworkNbtReader.h
//   · kMaxNbtDepth = 64
//   · ReadCompound 仅在 TAG_End 正常闭合时返回 true；截断/深度超限必须 false。
// 参考侧（本文件自写）：手工按网络 NBT 线格式拼字节，代码零共享。
//
// 线格式（compound 内容）：
//   字段 = tag(u8) nameLen(varint) name... value...
//   tag 8 string : valueLen(varint) value...
//   tag 9 list   : elemTag(u8) length(varint) [element...]...   （元素无名字）
//   tag 0        : compound 结束
// ============================================================================
#include <cstdint>
#include <cstdio>
#include <vector>
#include <string>
#include <json/json.h>
#include "Packets/NetworkNbtReader.h"

static int g_fail = 0;
static void check(bool cond, const char* what) {
    if (cond) std::printf("[ OK ] %s\n", what);
    else { std::printf("[FAIL] %s\n", what); ++g_fail; }
}

static void putVarint(std::vector<uint8_t>& b, uint64_t v) {
    while (v >= 0x80) { b.push_back((uint8_t)(v | 0x80u)); v >>= 7; }
    b.push_back((uint8_t)v);
}

// compound 内一个字段：tag + 名 + 原始 value 字节
static void putField(std::vector<uint8_t>& b, uint8_t tag,
                     const std::string& name,
                     const std::vector<uint8_t>& rawValue) {
    b.push_back(tag);
    putVarint(b, name.size());
    b.insert(b.end(), name.begin(), name.end());
    b.insert(b.end(), rawValue.begin(), rawValue.end());
}

static std::vector<uint8_t> strValue(const std::string& s) {
    std::vector<uint8_t> v;
    putVarint(v, s.size());
    v.insert(v.end(), s.begin(), s.end());
    return v;
}

// 嵌套 list 的 payload（元素类型固定为 list）：
// remaining = 内层还要套多少层 list；0 = 空 list。
static std::vector<uint8_t> nestedListPayload(int remaining) {
    std::vector<uint8_t> v;
    v.push_back(9);                       // elem tag = list
    putVarint(v, remaining > 0 ? 1u : 0u);
    if (remaining > 0) {
        std::vector<uint8_t> inner = nestedListPayload(remaining - 1);
        v.insert(v.end(), inner.begin(), inner.end());
    }
    return v;
}

// compound 内容：一个名为 "a" 的 list 字段 + TAG_End。
static std::vector<uint8_t> compoundWithNestedList(int lists) {
    std::vector<uint8_t> b;
    // 字段头：tag=9, name "a"
    b.push_back(9);
    putVarint(b, 1);
    b.push_back('a');
    // 外层 list payload：lists-1 层内层
    std::vector<uint8_t> p = nestedListPayload(lists - 1);
    b.insert(b.end(), p.begin(), p.end());
    b.push_back(0);                       // TAG_End
    return b;
}

int main() {
    // ---- T1 正常 compound：string 字段 greeting=hello + TAG_End ----
    {
        std::vector<uint8_t> b;
        putField(b, 8, "greeting", strValue("hello"));
        b.push_back(0);
        SubChunkClient::Reader rd(b);
        Json::Value out;
        const bool ok = NetworkNbt::ReadCompound(rd, out);
        check(ok && out.isMember("greeting") && out["greeting"] == "hello",
              "valid compound parses and field readable");
    }

    // ---- T2 截断：无 TAG_End（数据耗尽）必须 false ----
    {
        std::vector<uint8_t> b;
        putField(b, 8, "greeting", strValue("hello"));   // 故意不 append 0
        SubChunkClient::Reader rd(b);
        Json::Value out;
        check(!NetworkNbt::ReadCompound(rd, out),
              "truncated compound (no TAG_End) reported as failure");
    }

    // ---- T3 字段值声明长度超出缓冲：必须 false，不得越界读 ----
    {
        std::vector<uint8_t> b;
        std::vector<uint8_t> raw;
        putVarint(raw, 100);                 // 声称 100 字节，实际 0
        putField(b, 8, "greeting", raw);
        b.push_back(0);
        SubChunkClient::Reader rd(b);
        Json::Value out;
        check(!NetworkNbt::ReadCompound(rd, out),
              "oversized string declaration reported as failure");
    }

    // ---- T4 未知 tag：宽度不可知，必须 false ----
    {
        std::vector<uint8_t> b;
        std::vector<uint8_t> raw(1, 0);
        putField(b, 99, "x", raw);
        b.push_back(0);
        SubChunkClient::Reader rd(b);
        Json::Value out;
        check(!NetworkNbt::ReadCompound(rd, out),
              "unknown tag reported as failure");
    }

    // ---- T5/T6 嵌套 list 深度：64 层可过，65 层必须拒 ----
    // （最内层空 list 由 depth 63 的调用自身解析、不再递归；故递归帧
    //  达到 depth 64 的非空容器是第 65 层，守卫在该处触发。）
    {
        std::vector<uint8_t> ok64 = compoundWithNestedList(64);
        SubChunkClient::Reader rd(ok64);
        Json::Value out;
        check(NetworkNbt::ReadCompound(rd, out),
              "nested lists at depth 64 accepted");
    }
    {
        std::vector<uint8_t> bad65 = compoundWithNestedList(65);
        SubChunkClient::Reader rd(bad65);
        Json::Value out;
        check(!NetworkNbt::ReadCompound(rd, out),
              "nested lists at depth 65 rejected (stack-exhaustion guard)");
    }

    std::printf("==== network nbt guard: %s (failures=%d) ====\n",
                g_fail == 0 ? "PASS" : "FAIL", g_fail);
    return g_fail == 0 ? 0 : 1;
}
