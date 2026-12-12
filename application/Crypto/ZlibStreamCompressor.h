#pragma once

#include <vector>
//#define ZLIB_WINAPI
#include <zlib.h>
#include "ZlibCompress.h"

class ZlibStreamCompressor : public ZlibCompress{
public:
    explicit ZlibStreamCompressor(int level = Z_DEFAULT_COMPRESSION);
    ~ZlibStreamCompressor();

    // 处理数据块，返回处理后的数据
    std::vector<uint8_t> Compress(const std::vector<uint8_t>& data) override;
    std::vector<uint8_t> Decompress(const std::vector<uint8_t>& data) override;

    // 覆写基类的零分配版本：把 result 换成调用方的 out，于是整条压缩路径在数据量稳定时
    // 不再有任何堆分配。
    bool CompressInto(const std::vector<uint8_t>& data, std::vector<uint8_t>& out) override;

    // 覆写基类的零分配解压版本：把 result 换成调用方的 out。
    // 注意：不支持 out 与 data 同一对象。
    bool DecompressInto(const std::vector<uint8_t>& data, std::vector<uint8_t>& out) override;

    // 禁用拷贝和赋值
    ZlibStreamCompressor(const ZlibStreamCompressor&) = delete;
    ZlibStreamCompressor& operator=(const ZlibStreamCompressor&) = delete;

private:
    void initCompressor(int level);
    void initDecompressor();

    z_stream zs_d;
    z_stream zs_c;
    Byte* CompressBuffer;
    Byte* DecompressBuffer;
};


