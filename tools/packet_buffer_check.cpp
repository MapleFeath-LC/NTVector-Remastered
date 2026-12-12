// ============================================================================
//  packet_buffer_check.cpp —— PacketBuffer 封段字节正确性驱动（第 100 轮）
// ----------------------------------------------------------------------------
//  被测：application/Packets/PacketBuffer.h（驱动同源 include，非拷贝）
//
//  背景：sealActiveLocked 原实现是 `resize(n)` + `memcpy`，其中 resize 对
//  uint8_t 会**零填充** n 字节再被 memcpy 整段覆盖（每个封段多写一遍）。
//  第 100 轮改为 range 构造。本驱动断言「封段后的字节流仍是严格的
//  varint 长度前缀 + 包体，且与写入内容逐字节一致」—— 覆盖小段阈值多次封存、
//  跨段大包、残留活动段被 takeAll 一并投递三种情形。
//
//  退出码：0 = 全部成立；1 = 有 FAIL
// ============================================================================
#include "PacketBuffer.h"

#include <cstdio>
#include <cstring>
#include <vector>

static int g_total = 0;
static int g_fail  = 0;

static void expect(bool ok, const char* label) {
    ++g_total;
    if (ok) {
        std::printf("[ OK ] %s\n", label);
    } else {
        ++g_fail;
        std::printf("[FAIL] %s\n", label);
    }
}

// 读一个 varint32（不依赖被测实现，driver 侧独立实现）
static bool read_varint(const uint8_t* p, size_t n, size_t& pos, uint32_t& out) {
    out = 0;
    int shift = 0;
    while (pos < n) {
        uint8_t b = p[pos++];
        out |= (uint32_t)(b & 0x7F) << shift;
        if ((b & 0x80) == 0) return true;
        shift += 7;
        if (shift > 28) return false;
    }
    return false;
}

int main() {
    PacketBuffer buf(256);
    buf.setSegmentLimit(64);   // 小阈值 ⇒ 强制多次封段（正是 sealActiveLocked 的路径）

    // 4 个包：小 / 大（跨段）/ 小 / 中等
    std::vector<std::vector<uint8_t>> sent;
    sent.push_back(std::vector<uint8_t>(10, 0xAA));
    sent.push_back(std::vector<uint8_t>(200, 0xBB));
    sent.push_back(std::vector<uint8_t>(5, 0xCC));
    sent.push_back(std::vector<uint8_t>(70, 0xDD));

    bool ok_append = true;
    for (size_t i = 0; i < sent.size(); ++i) {
        ok_append = ok_append && buf.appendData(sent[i]);
    }
    expect(ok_append, "appendData 全部成功");

    buf.appendData(std::vector<uint8_t>());   // 空包：varint 0 + 无体，不应破坏流的对齐

    std::vector<BufferChunk> chunks = buf.takeAll();
    expect(!chunks.empty(), "takeAll 取到至少一段");
    expect(chunks.size() >= 2, "小段阈值下确实分了多段（覆盖 sealActiveLocked）");

    // 拼接所有段（chunk 为空指针是缺陷，单独断言）
    std::vector<uint8_t> merged;
    bool chunk_ok = true;
    for (size_t i = 0; i < chunks.size(); ++i) {
        if (!chunks[i]) { chunk_ok = false; continue; }
        merged.insert(merged.end(), chunks[i]->begin(), chunks[i]->end());
    }
    expect(chunk_ok, "所有 chunk 非空指针");

    // 逐包解析：必须恰好还原出 4 个包 + 1 个空包，且内容逐字节一致
    size_t pos = 0, idx = 0;
    bool match = true;
    const size_t expect_pkts = sent.size() + 1;   // +1 = 那个空包

    while (pos < merged.size()) {
        uint32_t len = 0;
        if (!read_varint(merged.data(), merged.size(), pos, len)) { match = false; break; }
        if (pos + len > merged.size()) { match = false; break; }
        if (idx >= sent.size()) {
            // 只允许最后一个「空包」
            if (len != 0) { match = false; }
        } else {
            if (sent[idx].size() != len) { match = false; break; }
            if (len && std::memcmp(merged.data() + pos, sent[idx].data(), len) != 0) {
                match = false; break;
            }
        }
        pos += len;
        ++idx;
    }
    expect(match, "封段字节与「varint 前缀 + 包体」逐字节一致");
    expect(idx == expect_pkts, "包数与写入数一致（含末尾空包）");
    expect(pos == merged.size(), "字节流长度自洽（无越界/无残留）");

    std::printf("---- packet_buffer 契约：%d 条，FAIL = %d ----\n", g_total, g_fail);
    return g_fail ? 1 : 0;
}
