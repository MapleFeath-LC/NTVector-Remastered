// PacketBuffer 容量上限契约测试（真常量）。
//
// 覆盖的既有加固（第 72 轮）
// -------------------------
//  P1  writePacketLocked 写入前拒绝：
//          if (required > MAX_SAFE_BUFFER_SIZE) return false;
//      ensureCapacityLocked 会把目标容量夹到 MAX_SAFE_BUFFER_SIZE；当 required 本身
//      超出该上限时，夹紧后 m_capacity < required，后续 memcpy 直接越界（堆溢出）。
//  P3  appendData / appendDataWithTimeout 把写入结果如实返回 false（而非静默丢弃）。
//  P4  setSegmentLimit 把入参夹到 MAX_SAFE_BUFFER_SIZE。
//
// 说明：appendBatch / appendRawSegment 已随批量下发接口（settingscommand_batch）下线
// 一并删除，P2（批量预检）不再有被测对象，本测试相应只保留 appendData 路径，
// 原先依赖缩减副本的 small-new / small-old 缩放对照实验随之移除。
//
// 用法：直接运行，退出码 0 = 全部通过。

#include <cstddef>
#include "Packets/PacketBuffer.h"

#include <cstdio>
#include <string>
#include <vector>

static int g_fail = 0;
static void expect(bool cond, const char* name, const std::string& extra = "") {
    std::printf("%s %s%s%s\n", cond ? "[PASS]" : "[FAIL]", name,
                extra.empty() ? "" : "  << ", extra.c_str());
    if (!cond) g_fail++;
}

static int run_real() {
    const size_t MAX = PacketBuffer::MAX_SAFE_BUFFER_SIZE;
    std::printf("MAX_SAFE_BUFFER_SIZE = %zu (%zu MB)\n", MAX, MAX / (1024 * 1024));

    {
        PacketBuffer pb;
        // 超上限的单包：packetTotal = varintLen + dataSize > MAX ⇒ 必须拒绝。
        // ⚠ 这里传 nullptr：守卫在触碰 data 之前就返回，故意用空指针证明「没解引用」。
        bool r = pb.appendData(nullptr, MAX);
        expect(!r, "appendData(dataSize = MAX) 必须被拒绝（varint 头已使其超上限）");
        expect(pb.currentSize() == 0, "拒绝后 currentSize 必须为 0");
        expect(pb.currentCapacity() == PacketBuffer::DEFAULT_SEGMENT_SIZE,
               "拒绝后容量不得因本次调用增长（不得先扩容再拒绝）",
               "cap=" + std::to_string(pb.currentCapacity()));
        // 拒绝必须计入 droppedWrites：Python 侧 settingscommand 不看返回值，
        // 插件只有靠这个计数才能发现「宿主丢弃了指令」。
        expect(pb.getStats().droppedWrites == 1,
               "拒绝一次后 droppedWrites 必须为 1",
               "dropped=" + std::to_string(pb.getStats().droppedWrites));
    }
    {
        PacketBuffer pb;
        bool r = pb.appendData(nullptr, MAX * 4);
        expect(!r, "appendData(dataSize = 4×MAX) 必须被拒绝");
    }
    {
        // 阳性对照：合法小包必须照常写入（守卫不得过度拒绝）。
        PacketBuffer pb;
        std::vector<uint8_t> ok(1024, 0xAB);
        bool r = pb.appendData(ok);
        expect(r, "appendData(1024 字节) 必须被接受");
        expect(pb.currentSize() == 1026, "写入后用量 = varint(1024)=2 + 1024 = 1026",
               "size=" + std::to_string(pb.currentSize()));
        expect(pb.getStats().droppedWrites == 0, "写入成功时 droppedWrites 必须保持 0");
    }
    {
        // setSegmentLimit 夹上限：传入 SIZE_MAX 不得让后续写入越过安全上限。
        PacketBuffer pb;
        pb.setSegmentLimit((size_t)-1);
        bool r = pb.appendData(nullptr, MAX);   // 仍必须被拒（守卫与段阈值无关）
        expect(!r, "setSegmentLimit(SIZE_MAX) 之后，超上限的包仍必须被拒绝");
    }
    return g_fail;
}

int main() {
    return run_real();
}
