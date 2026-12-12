#include "RequestChunkRadius.h"

uint32_t RequestChunkRadius::ID() const
{
    return IDRequestChunkRadius;
}

std::vector<unsigned char> RequestChunkRadius::Serializ()
{
	BinaryWriter Write(3);
	Write.WriteVarUInt32(ID());
	// chunk_radius 在协议里是 zigzag32（packet_request_chunk_radius），不是无符号 varint。
	// 原写成 WriteVarUInt：请求 6 会被服务端 zigzag 解成 3，实际半径只有一半。
	Write.WriteVarInt(ChunkRadius);
	Write.WriteUInt8(MaxChunkRadius);
	return Write.vect();
}
