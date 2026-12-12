#include "RemoveActor.h"

void RemoveActor::Deserializ(const std::vector<unsigned char>& pack) {
    // payload 已由 ConnectInstance 剥离包 ID，不能再跳 1 字节。
    BinaryReader br(pack.data(), pack.size(), BinaryReader::borrow);
    // 协议 entity_unique_id 为 zigzag64（与 CallbackManager::onRemoveActor 的
    // ReadZigZag64 同口径）；原实现按纯 LEB128 读会得到 2×值。
    EntityUniqueID = static_cast<int64_t>(br.ReadZigZag64());
}

std::vector<unsigned char> RemoveActor::Serializ() {
    BinaryWriter bw(20);
    bw.WriteVarUInt32(ID());
    bw.WriteVarInt64(EntityUniqueID);
    return bw.vect();
}
