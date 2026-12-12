#include "AvailableCommands.h"

void AvailableCommands::Deserializ(const std::vector<unsigned char>& pack) {
    // ConnectInstance::HandlePacket 在分发前**已剥离包 ID**，pack 就是纯 payload。
    // 原实现再跳过 1 字节，会丢掉首字段；空 payload 时 size()-1 还会变成 -1
    // 并触发 assign 巨额长度。这里直接整体作为 RawData。
    // ⚠ pack 为空时 data() 可为 nullptr，而标准对 basic_string::assign(const char*, 0)
    // 仍要求指针有效 —— 传 nullptr 是 UB。空包直接 clear。
    if (pack.empty()) {
        RawData.clear();
    } else {
        RawData.assign(reinterpret_cast<const char*>(pack.data()), pack.size());
    }
    // 末字节最高位=是否还有后续分片（沿用既有判定）
    Last = !RawData.empty() && ((RawData.back() & 0x80) != 0);
}

std::vector<unsigned char> AvailableCommands::Serializ() {
    BinaryWriter bw(RawData.size() + 10);
    bw.WriteVarUInt32(ID());
    bw.Write((const unsigned char*)RawData.c_str(), RawData.size());
    return bw.vect();
}
