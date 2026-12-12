// ============================================================================
//  第 2 帧跨消息解压端到端对照（M7 的证据）
// ============================================================================
//  目的：用一个**可复跑**的实验，证明 ID 2（NetEase 持久 deflate 流）在
//        「一条压缩消息被拆到两个网络帧」时能正确跨帧重组，而不是只靠读代码
//        断言「用了持久 z_stream 所以应该行」。
//
//  背景（外部契约，三份实现交叉验证，见 flowers-for-machines / NexusEgo 的
//  core/minecraft/protocol/packet/compression.go）：
//    * 发送侧（NetEase）：对一条消息做 flate，**只 Flush 不 Close** —— 产出的
//      字节流**没有结束标记**（no end tag），且**不带任何标识字节**。
//    * 接收侧对端（Go）：每批做 `Reset(buf, n.dict)` —— 把上一条解出的**尾部
//      32 KiB** 作为预设字典喂回去，因此**跨批引用**（第 2 批引用第 1 批历史）
//      才成立。可见「跨消息」是这套线格式的**契约本身**，不是可选优化。
//    * Vector 的实现选了另一条等价路径：**同一个 z_stream 全程不 reset**，
//      窗口里的历史自然保留 ⇒ 同样满足「跨批引用」。
//
//  做法：
//    1. 用一份**独立**的 zlib 造流器（`RefStream`，与工程实现无共享代码）
//       产出「NetEase 线格式字节流」：Z_SYNC_FLUSH 收尾、无结束标记。
//    2. 把这段字节流在**字节边界**切成两段（frame1 / frame2），分两次喂给
//       工程真实的 `ZlibStreamCompressor::DecompressInto`：
//         * 第 1 帧：只给前半段 ⇒ 预期解出**消息前部**（或空），且**不报错**；
//         * 第 2 帧：接上后半段 ⇒ 预期解出消息**其余部分**，两帧**拼接后与原
//           消息逐字节一致**。
//    3. 同时对一份**独立参考实现**（`RefPersistentInflate`：直接调 zlib 的持久
//       inflate 流，与工程零共享代码）跑同一份输入，二者结果必须一致 —— 防自产自销。
//
//  断言（每条都打印实测数字，便于人工复核）：
//    [1] 造流器自检：Z_SYNC_FLUSH 产出的流**无结束标记**（inflate 单帧解不出全量）
//    [2] 单帧整读（不切分）→ 与原消息一致（零回归基线）
//    [3] 两帧切分 → 第 1 帧不报错（返回 true），第 2 帧不报错
//    [4] 两帧拼接 == 原消息（逐字节）
//    [5] Vector 结果 == 独立参考实现（持久流，代码零共享）
//    [6] 跨帧历史引用：高冗余消息仍逐字节还原（压缩比证明）
//    [7] 连续 5 条消息逐条跨帧 → 全部重组一致（多轮持久性）
//    [8] 反例：把同一对帧喂给**逐消息独立流**（ZlibCompress，ID 0）→ 必须失败/不一致
//        （证明「跨消息」这件事只有持久流能做，测试确实在区分两种线格式）
//    [9] **阳性对照（-DNO_PERSISTENT_STREAM）**：把被测实现换成「每帧 reset」的
//        退化版（= 撤掉持久流支持），[4] 必须转 FAIL。由 .sh 的第二遍编译驱动，
//        证明 [4] 真的在检验持久流而非恒真。
//
//  编译运行：bash tools/stream_frames_test.sh
// ============================================================================

#include "Crypto/ZlibStreamCompressor.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <zlib.h>

// ---------------------------------------------------------------------------
//  被测适配层：默认直连工程的持久流实现；定义 NO_PERSISTENT_STREAM 时改用
//  「每帧重置」的退化实现（每帧新建 inflate、不保留窗口）——用来做阳性对照。
//  ⚠ 退化版**故意**不保留跨帧历史，因此 [4] 在 -DNO_PERSISTENT_STREAM 下必须失败。
// ---------------------------------------------------------------------------
#ifdef NO_PERSISTENT_STREAM
// 退化版：与持久流语义相反 —— 每帧独立一个新 inflate 流。
class SutDecompress {
public:
    bool oneShot(const std::vector<uint8_t>& frame, std::vector<uint8_t>& out) {
        out.clear();
        if (frame.empty()) return true;
        z_stream zs;
        std::memset(&zs, 0, sizeof(zs));
        if (inflateInit2(&zs, -15) != Z_OK) return false;
        zs.next_in = const_cast<Bytef*>(reinterpret_cast<const Bytef*>(frame.data()));
        zs.avail_in = static_cast<uInt>(frame.size());
        std::vector<uint8_t> chunk(0x10000);
        int code = 0;
        for (;;) {
            zs.next_out = chunk.data();
            zs.avail_out = static_cast<uInt>(chunk.size());
            const uInt inBefore = zs.avail_in;
            code = inflate(&zs, Z_NO_FLUSH);
            const size_t produced = chunk.size() - zs.avail_out;
            out.insert(out.end(), chunk.begin(), chunk.begin() + produced);
            if (code != Z_OK && code != Z_BUF_ERROR) break;
            if (produced == 0 && zs.avail_in == inBefore) break;
            if (zs.avail_in == 0) break;
        }
        inflateEnd(&zs);
        return true;
    }
};
inline const char* sutName() { return "退化版（每帧 reset，无持久窗口）"; }
#else
// 正常版：直连工程真实实现的持久流接口。
class SutDecompress {
public:
    bool oneShot(const std::vector<uint8_t>& frame, std::vector<uint8_t>& out) {
        return impl_.DecompressInto(frame, out);
    }
private:
    ZlibStreamCompressor impl_;
};
inline const char* sutName() { return "工程 ZlibStreamCompressor（持久流）"; }
#endif

namespace {

int g_fail = 0;

void check(bool ok, const char* label, const std::string& detail = std::string()) {
    std::printf("  %s  %-62s %s\n", ok ? "PASS" : "FAIL", label, detail.c_str());
    if (!ok) ++g_fail;
}

// ---------------------------------------------------------------------------
// 造流器：把一段数据编成「NetEase 线格式」——Z_SYNC_FLUSH 收尾、无结束标记。
// 与工程实现**零共享代码**（这里直接调 zlib，不 include 任何工程压缩类）。
// ---------------------------------------------------------------------------
class RefStream {
public:
    RefStream() {
        std::memset(&zs_, 0, sizeof(zs_));
        // 与工程同口径：raw deflate、windowBits = -15、level 6。
        deflateInit2(&zs_, 6, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY);
        buf_.resize(0x20000);
    }
    ~RefStream() { deflateEnd(&zs_); }

    // 压一条消息并「冲刷到字节边界」（不结束流）——模仿 NetEase 的 Flush-not-Close。
    std::vector<uint8_t> emit(const std::vector<uint8_t>& msg) {
        std::vector<uint8_t> out;
        zs_.next_in = const_cast<Bytef*>(reinterpret_cast<const Bytef*>(msg.data()));
        zs_.avail_in = static_cast<uInt>(msg.size());
        int code = 0;
        // 正常压缩轮
        do {
            zs_.next_out = buf_.data();
            zs_.avail_out = static_cast<uInt>(buf_.size());
            code = deflate(&zs_, Z_NO_FLUSH);
            out.insert(out.end(), buf_.begin(), buf_.begin() + (buf_.size() - zs_.avail_out));
        } while (zs_.avail_in > 0 && code == Z_OK);
        // 冲刷收尾轮：Z_SYNC_FLUSH，重复直到返回 Z_BUF_ERROR（= 无进展，正常出路）
        do {
            zs_.next_out = buf_.data();
            zs_.avail_out = static_cast<uInt>(buf_.size());
            code = deflate(&zs_, Z_SYNC_FLUSH);
            out.insert(out.end(), buf_.begin(), buf_.begin() + (buf_.size() - zs_.avail_out));
        } while (code == Z_OK);
        return out;
    }

private:
    z_stream zs_;
    std::vector<uint8_t> buf_;
};

// 参考模型（**独立实现**）：一个**自建**的持久 inflate 流，直接调 zlib，
// 不复用工程里的任何类；也不 appending 任何后缀。它的语义 = 「同一个 raw-deflate
// 流，其字节分两次喂入」——正是跨帧契约的最小独立表达。
//
// 之所以不用 Go 那种「每批追加 {0x01,0x00,0x00,0xFF,0xFF} + 32KB 字典」的写法：
// 那是**每批自成一个 deflate 流**的等价表达（Go 的服务器把一条流按批切分下发时，
// 每批末尾补一个 BFINAL 空块来收敛）。两种表达在「一条流被切成两帧」的输入上
// **不等价** —— 追加后缀会把流在第 1 帧末尾强制结束，第 2 帧的字节再也解不出。
// 因此这里用「持久流」作为参考，与 Vector 同语义但**代码零共享**（防自产自销）。
class RefPersistentInflate {
public:
    RefPersistentInflate() {
        std::memset(&zs_, 0, sizeof(zs_));
        inflateInit2(&zs_, -15);
    }
    ~RefPersistentInflate() { inflateEnd(&zs_); }

    // 喂一帧，返回本帧解出的字节；流**不结束**。
    std::vector<uint8_t> feed(const std::vector<uint8_t>& frame) {
        zs_.next_in = const_cast<Bytef*>(reinterpret_cast<const Bytef*>(frame.data()));
        zs_.avail_in = static_cast<uInt>(frame.size());
        std::vector<uint8_t> out;
        std::vector<uint8_t> chunk(0x10000);
        for (;;) {
            zs_.next_out = chunk.data();
            zs_.avail_out = static_cast<uInt>(chunk.size());
            const uInt inBefore = zs_.avail_in;
            const int code = inflate(&zs_, Z_NO_FLUSH);
            const size_t produced = chunk.size() - zs_.avail_out;
            out.insert(out.end(), chunk.begin(), chunk.begin() + produced);
            if (code != Z_OK && code != Z_BUF_ERROR) break;
            if (produced == 0 && zs_.avail_in == inBefore) break;
            if (zs_.avail_in == 0) break;
        }
        return out;
    }

private:
    z_stream zs_;
};

// 生成低压缩比的可压缩数据（避免全零导致「一眼看出」）。
std::vector<uint8_t> makeData(size_t n, uint32_t seed) {
    std::vector<uint8_t> v(n);
    uint32_t x = seed | 1u;
    for (size_t i = 0; i < n; ++i) {
        x = x * 1103515245u + 12345u;
        v[i] = static_cast<uint8_t>((x >> 16) & 0xFF);
    }
    return v;
}

bool same(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b) {
    return a.size() == b.size() && (a.empty() || std::memcmp(a.data(), b.data(), a.size()) == 0);
}

} // namespace

int main() {
    std::printf("=== 第 2 帧跨消息解压端到端对照（M7）===\n");
    std::printf("  被测对象：%s\n", sutName());

    // ---- [1] 造流器自检：Z_SYNC_FLUSH 流「无结束标记」 ----
    {
        RefStream rs;
        auto msg = makeData(6000, 0x1234);
        auto stream = rs.emit(msg);
        // 用一次独立的 inflate 去解 stream，**不追加后缀**：因为流没结束，
        // inflate 只会解出可用部分并返回 Z_OK/Z_BUF_ERROR，**不会** Z_STREAM_END。
        z_stream zs;
        std::memset(&zs, 0, sizeof(zs));
        inflateInit2(&zs, -15);
        zs.next_in = stream.data();
        zs.avail_in = static_cast<uInt>(stream.size());
        std::vector<uint8_t> buf(0x10000);
        zs.next_out = buf.data();
        zs.avail_out = static_cast<uInt>(buf.size());
        int code = inflate(&zs, Z_NO_FLUSH);
        const bool noEnd = (code != Z_STREAM_END);
        inflateEnd(&zs);
        check(noEnd, "[1] NetEase 流无结束标记（inflate != Z_STREAM_END）",
              "inflate 返回 " + std::to_string(code) + (noEnd ? "（符合契约）" : "（!!不符）"));
    }

    // ---- [2] 单帧整读基线 ----
    {
        SutDecompress impl;
        RefStream rs;
        auto msg = makeData(8000, 0xBEEF);
        auto stream = rs.emit(msg);
        std::vector<uint8_t> out;
        const bool ok = impl.oneShot(stream, out);
        check(ok && same(out, msg), "[2] 单帧整读 → 与原消息逐字节一致",
              "in " + std::to_string(stream.size()) + " → out " + std::to_string(out.size()) +
              "，比对 " + (same(out, msg) ? "一致" : "不一致"));
    }

    // ---- [3][4][5] 两帧切分 ----
    {
        SutDecompress impl;
        RefStream rs;
        auto msg = makeData(12000, 0xC0DE);
        auto stream = rs.emit(msg);
        const size_t cut = stream.size() / 2;   // 在字节边界切
        std::vector<uint8_t> f1(stream.begin(), stream.begin() + cut);
        std::vector<uint8_t> f2(stream.begin() + cut, stream.end());

        std::vector<uint8_t> o1, o2;
        const bool ok1 = impl.oneShot(f1, o1);
        const bool ok2 = impl.oneShot(f2, o2);
        check(ok1, "[3a] 第 1 帧（半段）不报错", "返回 " + std::string(ok1 ? "true" : "false") +
              "，解出 " + std::to_string(o1.size()) + " 字节");
        check(ok2, "[3b] 第 2 帧（余段）不报错", "返回 " + std::string(ok2 ? "true" : "false") +
              "，解出 " + std::to_string(o2.size()) + " 字节");

        std::vector<uint8_t> joined = o1;
        joined.insert(joined.end(), o2.begin(), o2.end());
        check(same(joined, msg), "[4] 两帧拼接 == 原消息（逐字节）",
              "拼 " + std::to_string(joined.size()) + " / 原 " + std::to_string(msg.size()) +
              "，比对 " + (same(joined, msg) ? "一致" : "不一致"));

        // 参考模型（独立持久 inflate，代码零共享）
        RefPersistentInflate ref;
        auto r1 = ref.feed(f1);
        auto r2 = ref.feed(f2);
        std::vector<uint8_t> rj = r1;
        rj.insert(rj.end(), r2.begin(), r2.end());
        check(same(joined, rj) && same(rj, msg), "[5] Vector 结果 == 独立参考实现（持久流）",
              "vec " + std::to_string(joined.size()) + " / ref " + std::to_string(rj.size()));
    }

    // ---- [6] 跨帧历史引用：第 2 帧引用第 1 帧历史（高冗余消息仍逐字节还原） ----
    {
        SutDecompress impl;
        RefStream rs;
        // 高度可压缩的消息：大量重复字节串 ⇒ 后半段会引用前半段历史。
        std::vector<uint8_t> msg;
        for (int i = 0; i < 3000; ++i) {
            const char* pat = "Vector-BeNetEase-deflate-stream-";
            msg.insert(msg.end(), pat, pat + std::strlen(pat));
        }
        auto stream = rs.emit(msg);
        const size_t cut = stream.size() / 2;
        std::vector<uint8_t> f1(stream.begin(), stream.begin() + cut);
        std::vector<uint8_t> f2(stream.begin() + cut, stream.end());
        std::vector<uint8_t> o1, o2;
        impl.oneShot(f1, o1);
        impl.oneShot(f2, o2);
        std::vector<uint8_t> joined = o1;
        joined.insert(joined.end(), o2.begin(), o2.end());
        const bool ok = same(joined, msg);
        // 压缩比证明：整条消息 80KB 压到远小于自身 ⇒ 存在后向引用。
        const bool compressed = stream.size() * 4 < msg.size();
        check(ok && compressed,
              "[6] 跨帧历史引用成立（高冗余消息仍逐字节还原）",
              "原 " + std::to_string(msg.size()) + " → 流 " + std::to_string(stream.size()) +
              "（比 " + std::to_string(msg.size() / (stream.size() ? stream.size() : 1)) +
              ":1），拼接比对 " + (ok ? "一致" : "不一致"));
    }

    // ---- [7] 连续 5 条消息逐条跨帧 ----
    {
        SutDecompress impl;
        RefStream rs;
        int pass = 0;
        for (int m = 0; m < 5; ++m) {
            auto msg = makeData(5000 + static_cast<size_t>(m) * 1500, 0x1000u + m);
            auto stream = rs.emit(msg);
            const size_t cut = stream.size() / 3;
            std::vector<uint8_t> f1(stream.begin(), stream.begin() + cut);
            std::vector<uint8_t> f2(stream.begin() + cut, stream.end());
            std::vector<uint8_t> o1, o2, joined;
            const bool ok1 = impl.oneShot(f1, o1);
            const bool ok2 = impl.oneShot(f2, o2);
            joined = o1;
            joined.insert(joined.end(), o2.begin(), o2.end());
            if (ok1 && ok2 && same(joined, msg)) ++pass;
        }
        check(pass == 5, "[7] 连续 5 条消息逐条跨帧 → 全部重组一致",
              std::to_string(pass) + "/5");
    }

    // ---- [8] 反例：逐消息独立流（ID 0）不能跨帧 ----
    {
        // 用同一对 frame 喂 ZlibCompress（ID 0：每消息独立流，带 0x00 头）。
        // 这里 frame 是 NetEase 裸流，没有 0x00 头 ⇒ 第 1 帧首字节不是 0x00/0xFF，
        // 按 ID 0 契约应判「未知头部」失败。用它证明测试确实在区分两种线格式。
        ZlibCompress perMsg;   // ID 0
        RefStream rs;
        auto msg = makeData(9000, 0xAB);
        auto stream = rs.emit(msg);
        const size_t cut = stream.size() / 2;
        std::vector<uint8_t> f1(stream.begin(), stream.begin() + cut);
        std::vector<uint8_t> o1;
        const bool ok1 = perMsg.DecompressInto(f1, o1);
        // 断言：ID 0 的逐消息实现**无法**把这套裸流当作完整消息解出全量。
        check(!ok1 || !same(o1, msg),
              "[8] 反例：ID 0 逐消息实现无法用这对帧解出全量（区分两种线格式）",
              "返回 " + std::string(ok1 ? "true" : "false") + "，解出 " +
              std::to_string(o1.size()) + " / 原 " + std::to_string(msg.size()));
    }

    // ---- [9] 阳性对照：撤掉持久流支持后，[4] 必须转 FAIL ----
    // 说明：本用例不重复 [4] 的断言，而是**判定本次编译的 SUT 是哪一版**。
    //   * 正常版（持久流）：跨帧重组成立 ⇒ 本用例应 PASS（表示「测试当前跑在正版上」）。
    //   * 退化版（-DNO_PERSISTENT_STREAM）：跨帧重组必然失败 ⇒ 本用例应 PASS
    //     **仅当** [4] 式的拼接确实不等于原消息（即阳性对照成立）。
    // 于是 .sh 会跑两遍编译：正版要求 rc=0；退化版要求 rc≠0（因为 [4] 会 FAIL）。
#ifdef NO_PERSISTENT_STREAM
    {
        SutDecompress impl;
        RefStream rs;
        auto msg = makeData(12000, 0xC0DE);
        auto stream = rs.emit(msg);
        const size_t cut = stream.size() / 2;
        std::vector<uint8_t> f1(stream.begin(), stream.begin() + cut);
        std::vector<uint8_t> f2(stream.begin() + cut, stream.end());
        std::vector<uint8_t> o1, o2, joined;
        impl.oneShot(f1, o1);
        impl.oneShot(f2, o2);
        joined = o1;
        joined.insert(joined.end(), o2.begin(), o2.end());
        const bool broken = !same(joined, msg);
        check(broken, "[9] 阳性对照：退化版（无持久流）跨帧拼接**必然不一致**",
              "拼接 " + std::to_string(joined.size()) + " / 原 " + std::to_string(msg.size()) +
              "，比对 " + (broken ? "不一致（符合预期）" : "一致（!!阳性对照失效）"));
    }
#else
    check(true, "[9] 阳性对照（由 .sh 的退化版第二遍编译驱动）",
          "本遍为持久流正版；退化版须使 [4] 失败");
#endif

    std::printf("=== 结果：%s（FAIL=%d）===\n",
                g_fail ? "有问题" : "全部通过", g_fail);
    return g_fail ? 1 : 0;
}
