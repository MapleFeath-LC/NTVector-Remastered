#include "ZlibStreamCompressor.h"
#include <stdexcept>
#include <cstring>
#include <algorithm>   // std::min —— 解压上限截断用

ZlibStreamCompressor::ZlibStreamCompressor(int level){
    // 关键步骤：用 memset 清零整个结构体（避免随机值）
    memset(&zs_c, 0, sizeof(z_stream));
    memset(&zs_d, 0, sizeof(z_stream));
    initCompressor(level);
    initDecompressor();
}

ZlibStreamCompressor::~ZlibStreamCompressor() {
    deflateEnd(&zs_c);
    delete[] CompressBuffer;
    inflateEnd(&zs_d);
    delete[] DecompressBuffer;
}

std::vector<uint8_t> ZlibStreamCompressor::Compress(const std::vector<uint8_t>& data)
{
    std::vector<unsigned char> result;
    if (data.empty()) {
        return result;
    }
    result.reserve(data.size() / 2);
    Byte* Buffer = CompressBuffer;
    zs_c.next_in = const_cast<Byte*>(reinterpret_cast<const Byte*>(data.data()));
    zs_c.avail_in = static_cast<uInt>(data.size());
    zs_c.next_out = Buffer;
    zs_c.avail_out = 0x20000;
    int code = 0;
    while (true) {
        // 必须用 Z_NO_FLUSH 常量而非裸 0，与下方收尾的 Z_SYNC_FLUSH 成对出现。
        code = deflate(&zs_c, Z_NO_FLUSH);
        // code 非 Z_OK 且无进展 → 状态异常，立刻止损而不是空转。
        if (code != Z_OK && code != Z_BUF_ERROR) {
            LOG(LOG_NETWORK, "ZlibStreamCompressor::Compress deflate failed: ", code);
            return std::vector<uint8_t>();
        }
        if (!zs_c.avail_out) {
            zs_c.next_out = Buffer;
            zs_c.avail_out = 0x20000;
            result.insert(result.end(), Buffer, Buffer + 0x20000);
        }
        if (!zs_c.avail_in)
            break;
        if (code == Z_BUF_ERROR) {
            LOG(LOG_NETWORK, "ZlibStreamCompressor::Compress stalled");
            return std::vector<uint8_t>();
        }
    }
    do {
        if (!zs_c.avail_out) {
            zs_c.next_out = Buffer;
            zs_c.avail_out = 0x20000;
            result.insert(result.end(), Buffer, Buffer + 0x20000);
        }
        // ⚠ 这里必须是 Z_SYNC_FLUSH(2)，与原实现一致。
        // 本类用的是**跨消息持久的 deflate 流**：每条消息只把当前输入冲刷到字节边界就交付，
        // 流本身不结束（对端也用同一个持久 inflate 流接收，靠字节边界切分消息）。
        // 收尾循环的退出条件是 `code != Z_OK` —— 第二次调用因为「输入已排空 + 重复 flush」
        // 返回 Z_BUF_ERROR(-5)，循环正是在这一刻退出的，**-5 是正常出路而非错误**。
        // ⚠⚠ 绝不能改成 Z_FINISH(4)：第一次调用即返回 Z_STREAM_END(1)，循环立刻退出，
        // 流进入 FINISH_STATE；下一条消息的 `while(true)` 因 deflate 恒返回 -5 且不消费输入
        // 而**永不退出** —— 发送线程 100% 占核且再也发不出任何数据（已用 harness 实测复现：
        // Z_SYNC_FLUSH 下连发 3 条消息每条都完整可解，Z_FINISH 下第 2 条直接卡死）。
        code = deflate(&zs_c, Z_SYNC_FLUSH);
    } while (!code);
    result.insert(result.end(), Buffer, Buffer + (0x20000 - zs_c.avail_out));

    return result;
}

// 零分配版本：逻辑与上面的 Compress 一致，只是把 result 换成调用方的 out。
// 保留两个独立实现是刻意的：Compress 是既有调用点依赖的签名，改动其内部实现风险更大。
bool ZlibStreamCompressor::CompressInto(const std::vector<uint8_t>& data, std::vector<uint8_t>& out)
{
    out.clear();
    if (data.empty()) {
        return true;
    }
    // out 的容量跨块复用：先按输入量级预留，数据量稳定时后续块零分配。
    // 注意这里 reserve 的是 data.size()/2 的下界，超出部分交给 insert 自然增长，
    // 增长一次之后容量就稳定了（不会像按实际输出精确分配那样每块都变）。
    if (out.capacity() < data.size() / 2) {
        out.reserve(data.size() / 2);
    }
    Byte* Buffer = CompressBuffer;
    zs_c.next_in = const_cast<Byte*>(reinterpret_cast<const Byte*>(data.data()));
    zs_c.avail_in = static_cast<uInt>(data.size());
    zs_c.next_out = Buffer;
    zs_c.avail_out = 0x20000;
    int code = 0;
    while (true) {
        // Z_NO_FLUSH 常量（=0），避免裸魔数。
        code = deflate(&zs_c, Z_NO_FLUSH);
        if (code != Z_OK && code != Z_BUF_ERROR) {
            LOG(LOG_NETWORK, "ZlibStreamCompressor::CompressInto deflate failed: ", code);
            out.clear();
            return false;
        }
        if (!zs_c.avail_out) {
            zs_c.next_out = Buffer;
            zs_c.avail_out = 0x20000;
            out.insert(out.end(), Buffer, Buffer + 0x20000);
        }
        if (!zs_c.avail_in)
            break;
        if (code == Z_BUF_ERROR) {
            LOG(LOG_NETWORK, "ZlibStreamCompressor::CompressInto stalled");
            out.clear();
            return false;
        }
    }
    do {
        if (!zs_c.avail_out) {
            zs_c.next_out = Buffer;
            zs_c.avail_out = 0x20000;
            out.insert(out.end(), Buffer, Buffer + 0x20000);
        }
        // ⚠ 必须是 Z_SYNC_FLUSH(2)，与原实现一致：本类是跨消息持久的 deflate 流，
        // 每条消息只冲刷到字节边界、不结束流（对端同样用持久 inflate 流按字节边界切分）。
        // 退出条件 `code != Z_OK`：第二次调用因重复 flush 返回 Z_BUF_ERROR(-5) 而退出，
        // **-5 是正常出路**。改成 Z_FINISH 会让第 2 条消息起在整个 while(true) 里死循环
        // （详见 Compress 内的实测说明）。
        code = deflate(&zs_c, Z_SYNC_FLUSH);
    } while (!code);
    out.insert(out.end(), Buffer, Buffer + (0x20000 - zs_c.avail_out));

    return true;
}

std::vector<uint8_t> ZlibStreamCompressor::Decompress(const std::vector<uint8_t>& data)
{
    std::vector<unsigned char> result;
    if (data.empty()) {
        return result;
    }
    result.reserve(data.size() * 3);
    //uLong size_ = zs_d.total_out;
    // ⚠ 本类**不解析任何协议标识字节**：与之配对的 Compress 产出的是「裸 raw deflate 字节流」，
    // 对端也用同一个持久 inflate 流按字节边界接收。这里若擅自吞掉首字节，会把 deflate 数据的
    // 第一个字节当成标识丢掉 ⇒ 整段流错位（原实现从未这样做过）。
    Byte* Buffer = DecompressBuffer;
    zs_d.next_in = const_cast<Byte*>(reinterpret_cast<const Byte*>(data.data()));
    zs_d.avail_in = static_cast<uInt>(data.size());
    int code = 0;
    while (true) {
        // 【解压炸弹防护】与零分配版一致：输出由不可信输入驱动，超限即按失败处理。
        if (result.size() >= kMaxDecompressedSize) {
            LOG(LOG_NETWORK, "ZlibStreamCompressor::Decompress output exceeds limit (",
                kMaxDecompressedSize, " bytes)");
            result.clear();
            break;
        }
        zs_d.next_out = Buffer;
        zs_d.avail_out = 0x10000;
        const size_t availInBefore = zs_d.avail_in;
        const size_t sizeBefore = result.size();
        code = inflate(&zs_d, Z_NO_FLUSH);
        const size_t produced = 0x10000 - zs_d.avail_out;
        // 单轮产出后同样不得超过上限：一次 inflate 最多填满 0x10000，正常不会越界，
        // 这里显式收敛，避免 result 超出上限后才在下轮被判出（多留一份内存）。
        if (sizeBefore + produced > kMaxDecompressedSize) {
            LOG(LOG_NETWORK, "ZlibStreamCompressor::Decompress output exceeds limit (",
                kMaxDecompressedSize, " bytes)");
            result.clear();
            break;
        }
        result.insert(result.end(), Buffer, Buffer + produced);
        if (code)
            break;
        // 原实现此处写作 `zs_d.avail_in == code`（code 恒为 0）—— 语义上等价于 ==0，
        // 但把「输入已排空」和「返回码」混为一谈。这里保持等价判定并写清意图。
        if (zs_d.avail_out && zs_d.avail_in == 0)
            break;
        // 无进展防护：既没消费输入也没产出输出，说明输入截断或流非法，
        // 再转下去只是空转（原实现会在此永久自旋，把接收线程 100% 占住）。
        if (produced == 0 && zs_d.avail_in == availInBefore) {
            LOG(LOG_NETWORK, "ZlibStreamCompressor::Decompress stalled");
            result.clear();
            break;
        }
    }
    //result.resize(zs_d.total_out - size_);
    return result;
}

// 零分配版本：逻辑与上面的 Decompress 一致，把 result 换成调用方的 out。
// 直接以 out 的连续内存作为 inflate 输出区，省掉「先 inflate 到 DecompressBuffer 再整段
// insert」的那次拷贝，并让容量在包间复用。
// 注意：本函数会先 clear() out 再读 data，不支持二者同一对象。
bool ZlibStreamCompressor::DecompressInto(const std::vector<uint8_t>& data,
                                          std::vector<uint8_t>& out)
{
    out.clear();
    if (data.empty()) {
        return true;
    }

    // out 的容量跨包复用。注意这里**只保证 size >= initial**，不再沿用
    // 「size = capacity」的写法：capacity 可能因上一条超大包而远大于本包所需，
    // resize 到 capacity 会对整段容量做零填充，是每包一次的无谓 memset。
    // ⚠ 这里**不解析协议标识字节**：与之配对的 CompressInto 产出的是裸 raw deflate 字节流，
    // 对端也用持久 inflate 流按字节边界接收（详见 Decompress 内的说明）。
    const size_t initial = data.size() * 3;
    if (out.size() < initial) {
        out.resize(initial);
    }

    zs_d.next_in = const_cast<Byte*>(reinterpret_cast<const Byte*>(data.data()));
    zs_d.avail_in = static_cast<uInt>(data.size());

    size_t written = 0;
    bool ok = true;
    while (true) {
        const uInt chunk = 0x10000;
        if (out.size() - written < chunk) {
            // 【解压炸弹防护】扩容前先判上限：输出完全由不可信网络输入驱动，
            // 缺了这一步，高压缩比流会让 out 无限增长直到 OOM。
            // 上限取基类 kMaxDecompressedSize（= 接收链的单包长度上限），
            // 超过这个值的解压结果必然会被 HandlePacket 丢弃，多解无用。
            if (written >= kMaxDecompressedSize) {
                LOG(LOG_NETWORK, "ZlibStreamCompressor::DecompressInto output exceeds limit (",
                    kMaxDecompressedSize, " bytes)");
                ok = false;
                break;
            }
            // 截断到上限：单次 resize 不得超过 kMaxDecompressedSize，否则会在
            // 「written 刚好不到上限」时一步冲过头，绕过上面的判定。
            out.resize((std::min)(written + chunk, kMaxDecompressedSize));
        }
        zs_d.next_out = reinterpret_cast<Byte*>(out.data() + written);
        zs_d.avail_out = chunk;
        const size_t availInBefore = zs_d.avail_in;
        const int code = inflate(&zs_d, Z_NO_FLUSH);
        const size_t produced = chunk - zs_d.avail_out;
        written += produced;
        if (code) {
            // 与 Decompress 一致：任何非 0 返回码都终止循环。
            // ⚠ 本类是**持久流**，正常收包时 inflate 通常返回 Z_OK(0) 并因「输入排空」退出循环
            // 结束标记或流已错位，需关注。
            // 对端误发结束标记或流已错位时，后续包会被当作同一流的续流继续解压，
            if (code == Z_STREAM_END) {
                LOG(LOG_NETWORK, "ZlibStreamCompressor::DecompressInto unexpected Z_STREAM_END on persistent stream; input=",
                    data.size(), "B, produced=", written, "B");
            } else {
                LOG(LOG_NETWORK, "ZlibStreamCompressor::DecompressInto inflate returned ", code,
                    " (Z_STREAM_END=1, Z_DATA_ERROR=-3, Z_BUF_ERROR=-5); input=", data.size(),
                    "B, produced=", written, "B");
            }
            ok = false;
            break;
        }
        if (zs_d.avail_out && zs_d.avail_in == 0)
            break;
        // 无进展防护：输入既没被消费、也没产出字节 → 截断/非法流，立刻止损
        // （原实现在这条路径上会永久自旋，把接收线程 100% 占住）。
        if (produced == 0 && zs_d.avail_in == availInBefore) {
            LOG(LOG_NETWORK, "ZlibStreamCompressor::DecompressInto stalled");
            ok = false;
            break;
        }
    }

    if (!ok) {
        // 持久 inflate 流一旦在半包处出错（输出超限 / Z_DATA_ERROR / 卡住），
        // 其内部状态（滑动窗口、未消费输入）已与服务端 deflate 流失步。
        // 若不 reset，下一包的输入会被当成上一包的续流，连锁 Z_DATA_ERROR。
        // reset 后流回到初始态：虽无法恢复本连接的压缩历史（服务端仍按旧状态发），
        // 但至少阻止错误雪崩，且对「偶发单包损坏」场景给后续包留一线机会。
        inflateReset(&zs_d);
        out.clear();
        return false;
    }
    out.resize(written);
    return true;
}

void ZlibStreamCompressor::initCompressor(int level) {
    CompressBuffer = new Byte[0x20000];
    // 使用原始DEFLATE格式（无zlib头尾）
    if (deflateInit2(&zs_c, level, Z_DEFLATED, -MAX_WBITS,
        8, Z_DEFAULT_STRATEGY) != Z_OK) {
        throw std::runtime_error("deflateInit2 failed");
    }
}

void ZlibStreamCompressor::initDecompressor() {
    DecompressBuffer = new Byte[0x10000];
    // 处理原始DEFLATE格式
    if (inflateInit2(&zs_d, -15) != Z_OK) {
        throw std::runtime_error("inflateInit2 failed");
    }
}
