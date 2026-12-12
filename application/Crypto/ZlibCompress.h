#pragma once
//#define ZLIB_WINAPI
/*
#include <zlib.h>
#include <vector>
class ZlibCompress
{
public:
	virtual ~ZlibCompress() = default;
	virtual std::vector<uint8_t> Compress(std::vector<uint8_t> data) ;
	virtual std::vector<uint8_t> Decompress(std::vector<uint8_t> data);
};
*/
#pragma once
#include <vector>
#include <cstdint>
#include <stdexcept>
#include <algorithm>   // std::min —— 解压上限截断用
#include <zlib.h>
#include "Logger.h"

//  ZlibCompress —— Minecraft 基岩版「网络设置」压缩层（raw DEFLATE，windowBits = -15）
//  消息格式：首字节是压缩标志
//  ⚠ 注意本类与派生类 ZlibStreamCompressor 是**两套不同的线格式**：
class ZlibCompress
{
public:
    // 解压输出的绝对上限（解压炸弹防护）。
    // 取 16 MiB：StartGame / LevelChunk 等大包解压后可达数 MB（StartGame 含方块/
    // 物品调色板、维度定义等，实测 2~8MB）。1 MiB 上限会截断半包，使持久 inflate
    // 流内部状态停在包中间，后续包全部 Z_DATA_ERROR。
    //   * 正常包：上限远大于任何实际包体 ⇒ 零影响；
    //   * 恶意/损坏流：高压缩比输入会在此处明确失败返回，而不是让 vector 翻倍到 OOM。
    // ⚠ 与 ConnectInstance 的 packetlength 上限是**同一个契约**，改动其一必须同步另一处。
    static constexpr size_t kMaxDecompressedSize = 16 * 1024 * 1024;

    ZlibCompress() = default;
    virtual ~ZlibCompress() { releaseStreams(); }

    // z_stream 归本对象所有：禁止拷贝/赋值，否则会双重 deflateEnd
    ZlibCompress(const ZlibCompress&) = delete;
    ZlibCompress& operator=(const ZlibCompress&) = delete;

    // ---------------- 压缩 ----------------

    // 返回「0x00 头部 + raw deflate 数据」；失败返回空 vector。
    virtual std::vector<uint8_t> Compress(const std::vector<uint8_t>& data) {
        std::vector<uint8_t> out;
        if (!CompressInto(data, out)) {
            return std::vector<uint8_t>();
        }
        return out;
    }

    // 压缩进调用方提供的缓冲（零分配版本）。
    // 返回值版本每块都要按 deflateBound(输入大小) 预分配再收缩；本版本写进 out，容量跨块
    // 复用，数据量稳定时零分配。
    // 语义：out 被清空并填入「0x00 头部 + deflate 数据」，失败时为空并返回 false。
    virtual bool CompressInto(const std::vector<uint8_t>& data, std::vector<uint8_t>& out) {
        out.clear();
        if (data.empty()) {
            return true;   // 空输入 → 空输出，不算失败
        }
        if (!ensureCompressor()) {
            return false;
        }
        // 本条消息独立成流：重置上一条 Z_FINISH 收尾后留下的 FINISH_STATE。
        // 缺了这一步，第二次调用时 deflate() 会一直返回 Z_BUF_ERROR 且不消费输入。
        deflateReset(m_cstream);

        m_cstream->avail_in = static_cast<uInt>(data.size());
        m_cstream->next_in = const_cast<Bytef*>(reinterpret_cast<const Bytef*>(data.data()));

        // 按**输入上界**一次性备足输出空间：deflate 需要一段连续可写的 avail_out 区间，
        // 中途扩容会让 next_out 失效。
        const size_t bound = deflateBound(m_cstream, static_cast<uLong>(data.size()));
        const size_t need = bound + 1;   // +1 为头部 0x00 预留
        // 必须用 resize（而不是「看 capacity 够不够」）：avail_out 取的是 size，
        // 只保证 capacity 会让 size 停留 0 → avail_out == 0 → 死循环。
        out.resize(need);

        out[0] = 0x00;
        m_cstream->avail_out = static_cast<uInt>(bound);
        m_cstream->next_out = reinterpret_cast<Bytef*>(out.data() + 1);

        const int ret = deflate(m_cstream, Z_FINISH);
        if (ret != Z_STREAM_END) {
            LOG(LOG_NETWORK, "deflate failed: ", ret);
            out.clear();
            return false;
        }

        // 收缩到实际大小。容量不因 resize 变小而降下来，因此下一块（同量级）不会再分配。
        out.resize(m_cstream->total_out + 1);
        return true;
    }

    // ---------------- 解压 ----------------

    // 解压；失败返回空 vector（调用方据此判定丢包）。
    virtual std::vector<uint8_t> Decompress(const std::vector<uint8_t>& data) {
        std::vector<uint8_t> out;
        if (!DecompressInto(data, out)) {
            return std::vector<uint8_t>();
        }
        return out;
    }

    // 解压进调用方提供的缓冲（零分配版本）。
    // 语义：out 被清空并填入解压结果，失败时为空且返回 false。
    // 注意：**不支持 out 与 data 是同一个对象**（本函数会先 clear() out 再读 data）。
    virtual bool DecompressInto(const std::vector<uint8_t>& data, std::vector<uint8_t>& out) {
        out.clear();
        if (data.empty()) {
            return true;   // 空输入 → 空输出
        }

        const uint8_t header = data[0];

        if (header == 0xFF) {
            // 头部是 FF：未压缩，直接返回去掉 FF 的数据
            if (data.size() > 1) {
                out.assign(data.begin() + 1, data.end());
            }
            return true;
        }

        if (header != 0x00) {
            return false;  // 未知头部
        }

        if (data.size() <= 1) {
            return true;   // 只有 00 字节 → 空结果
        }

        if (!ensureDecompressor()) {
            return false;
        }
        // 本条消息独立成流：重置上一条解压到 Z_STREAM_END 后留下的 DONE 状态。
        // 缺了这一步，第二条压缩包起 inflate() 会立即返回 Z_STREAM_END 且不消费输入，
        // 解压结果恒为空 → 之后所有压缩包被静默丢弃。
        inflateReset(m_dstream);

        const size_t inLen = data.size() - 1;
        m_dstream->avail_in = static_cast<uInt>(inLen);
        m_dstream->next_in = const_cast<Bytef*>(reinterpret_cast<const Bytef*>(data.data() + 1));

        // out 的容量跨包复用：首次按输入量的 4 倍起步（raw deflate 的实际压缩比通常远好于此）。
        // 同样必须用 resize 保证 size —— avail_out 取自 size，只扩 capacity 会让
        // avail_out 恒为 0，inflate 一直返回 Z_BUF_ERROR，形成 100% 占核的死循环。
        size_t outSize = inLen * 4;
        if (outSize < 1024) outSize = 1024;
        if (out.size() < outSize) {
            out.resize(outSize);
        }

        size_t written = 0;
        for (;;) {
            if (written == out.size()) {
                // 【解压炸弹防护】扩容前先判上限：本循环的输出完全由不可信输入驱动，
                // 缺了这一步，1 KiB 的压缩数据可让 out 一路翻倍到耗尽内存（OOM）。
                // 超限即按解压失败处理，与下面「无进展防护」同一条返回路径。
                if (out.size() >= kMaxDecompressedSize) {
                    LOG(LOG_NETWORK, "inflate output exceeds limit (",
                        kMaxDecompressedSize, " bytes), dropping packet");
                    out.clear();
                    return false;
                }
                // 至少翻倍：保证下一次 avail_out > 0，循环一定取得进展。
                // 上限截断：翻倍后不得超过 kMaxDecompressedSize，否则同一轮里
                // 会因为一次 resize 就突破上限（在 1MiB~2MiB 之间漏判）。
                out.resize((std::min)(out.size() * 2, kMaxDecompressedSize));
            }
            m_dstream->next_out = reinterpret_cast<Bytef*>(out.data() + written);
            m_dstream->avail_out = static_cast<uInt>(out.size() - written);

            const size_t availInBefore = m_dstream->avail_in;
            const int ret = inflate(m_dstream, Z_NO_FLUSH);
            const size_t produced = (out.size() - written) - m_dstream->avail_out;
            written += produced;

            if (ret == Z_STREAM_END) {
                break;   // 正常结束
            }
            if (ret != Z_OK && ret != Z_BUF_ERROR) {
                LOG(LOG_NETWORK, "inflate failed: ", ret);
                out.clear();
                return false;
            }
            // 【无进展防护】既没消费输入、也没产出输出，说明输入被截断或流非法，
            // 再转下去只是空转（原实现在这条路径上会把整个接收线程 100% 占住且永不返回）。
            if (produced == 0 && m_dstream->avail_in == availInBefore) {
                LOG(LOG_NETWORK, "inflate stalled (truncated or invalid deflate stream, ",
                    inLen, " bytes in)");
                out.clear();
                return false;
            }
        }

        out.resize(written);
        return true;
    }

    // 形参用 const&：函数体只读 data（交给 inflate 作输入），调用点传左值时不白拷整份文件。
    std::vector<uint8_t> MCPDecompress(const std::vector<uint8_t>& data)
    {
        z_stream stream = {};
        inflateInit(&stream);

        std::vector<uint8_t> output;
        size_t buffer_size = 1024;  // 初始缓冲区大小
        output.resize(buffer_size);

        // z_stream::next_in 是 `Bytef*`（zlib 的 z_const 默认为空 ⇒ 非 const），
        // 而形参现在是 const& ⇒ 照本文件 DecompressInto 的既有模式做 const_cast。
        // 安全性：data 仅作 inflate 的**输入**，本函数从不写它（只读 data.data()/size()）。
        stream.next_in = const_cast<Bytef*>(reinterpret_cast<const Bytef*>(data.data()));
        stream.avail_in = static_cast<uInt>(data.size());
        stream.next_out = output.data();
        stream.avail_out = static_cast<uInt>(buffer_size);

        int ret;
        do {
            ret = inflate(&stream, Z_NO_FLUSH);

            if (ret == Z_OK && stream.avail_out == 0) {
                // 【解压炸弹防护】与 DecompressInto 同理：扩容前先判上限。
                // 本处输入是本地 redirect.mcs（非网络），风险较低，但同一份数据可能
                // 来自被替换的运行时目录，仍按不可信处理。
                if (output.size() >= kMaxDecompressedSize) {
                    LOG(LOG_NETWORK, "MCPDecompress output exceeds limit (",
                        kMaxDecompressedSize, " bytes)");
                    inflateEnd(&stream);
                    return std::vector<uint8_t>();
                }
                // 缓冲区已满，需要扩容（截断到上限，理由同 DecompressInto）
                size_t old_size = output.size();
                buffer_size = (std::min)(buffer_size * 2, kMaxDecompressedSize);
                output.resize(buffer_size);

                stream.next_out = output.data() + old_size;
                stream.avail_out = static_cast<uInt>(buffer_size - old_size);
            }
        } while (ret == Z_OK);

        if (ret != Z_STREAM_END) {
            inflateEnd(&stream);
            return std::vector<uint8_t>();
        }

        // 调整到实际大小
        output.resize(stream.total_out);
        inflateEnd(&stream);
        return output;
    }

private:
    // 首次使用时初始化压缩流。失败返回 false（不抛异常，调用方按压缩失败处理）。
    bool ensureCompressor() {
        if (m_cstream) return true;
        m_cstream = new z_stream();
        // 使用原始 DEFLATE 格式（无 zlib 头尾）
        if (deflateInit2(m_cstream, Z_DEFAULT_COMPRESSION, Z_DEFLATED, -15, 8,
            Z_DEFAULT_STRATEGY) != Z_OK) {
            LOG(LOG_NETWORK, "deflateInit2 failed");
            delete m_cstream;
            m_cstream = nullptr;
            return false;
        }
        return true;
    }

    // 首次使用时初始化解压流。失败返回 false。
    bool ensureDecompressor() {
        if (m_dstream) return true;
        m_dstream = new z_stream();
        // 处理原始 DEFLATE 格式
        if (inflateInit2(m_dstream, -15) != Z_OK) {
            LOG(LOG_NETWORK, "inflateInit2 failed");
            delete m_dstream;
            m_dstream = nullptr;
            return false;
        }
        return true;
    }

    void releaseStreams() {
        if (m_cstream) { deflateEnd(m_cstream); delete m_cstream; m_cstream = nullptr; }
        if (m_dstream) { inflateEnd(m_dstream); delete m_dstream; m_dstream = nullptr; }
    }

    z_stream* m_cstream = nullptr;   // 压缩流（发送方向）
    z_stream* m_dstream = nullptr;   // 解压流（接收方向）
};
