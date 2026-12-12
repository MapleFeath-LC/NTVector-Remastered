#include "ChunkRadiusUpdated.h"

void ChunkRadiusUpdated::Deserializ(const std::vector<unsigned char>& pack) {
    BinaryReader br(pack.data(), pack.size(), BinaryReader::borrow);
    // chunk_radius 在协议里是 zigzag32（packet_chunk_radius_update：
    // tools/minecraft-data_1.21.120_protocol.json；flowers-for-machines 同字段亦用 io.Varint32，
    // 而它的 Varint32 实现就是 zigzag）。
    // BinaryReader 的 ReadVarInt32() 是**纯 LEB128**：服务端下发半径 6（线上字节 0x0c）会被
    // 读成 12，neolib_get_chunk_radius 等查询随之翻倍。必须用 ReadZigZag32()。
    Radius = static_cast<int32_t>(br.ReadZigZag32());
}

std::vector<unsigned char> ChunkRadiusUpdated::Serializ() {
    BinaryWriter bw(10);
    bw.WriteVarUInt32(ID());
    bw.WriteVarInt32(Radius);
    return bw.vect();
}
