#include "ServerboundLoadingScreen.h"

void ServerboundLoadingScreen::Deserializ(const std::vector<unsigned char>& pack) {
    BinaryReader br(pack.data(), pack.size(), BinaryReader::borrow);
    // type 是 zigzag32：必须用 ReadZigZag32()。BinaryReader 的 ReadVarInt32() 是**纯 LEB128**，
    // 会把服务端的 0x02 读成 2（本应读成 1）。两者的差异见 BinaryReader.h 顶部的类型对照表。
    Type = static_cast<int32_t>(br.ReadZigZag32());
    bool has = false;
    br.ReadBool(has);
    HasLoadingScreenID = has;
    if (has) {
        LoadingScreenID = br.ReadUInt32();   // lu32 = 定长小端
    }
}

std::vector<unsigned char> ServerboundLoadingScreen::Serializ() {
    BinaryWriter bw(8);
    // 包头是 varint
    bw.WriteVarUInt32(ID());
    bw.WriteVarInt32(Type);                 // zigzag32（WriteVarInt32 内部走 int_to_varint = zigzag）
    bw.WriteBool(HasLoadingScreenID);
    if (HasLoadingScreenID) {
        bw.WriteUInt32(LoadingScreenID);
    }
    return bw.vect();
}
