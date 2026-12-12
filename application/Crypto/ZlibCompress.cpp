#include "ZlibCompress.h"
//#define ZLIB_WINAPI
// 注：旧的 Compress/Decompress 实现（一次性 compress()/inflateInit 独立流）已移除，
// 现行实现见 ZlibCompress.h（deflateInit2(-15) + 流实例复用）。