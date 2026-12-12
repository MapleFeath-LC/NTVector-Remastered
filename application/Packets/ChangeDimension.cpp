#include "ChangeDimension.h"

// 字段表与编码见头文件顶部的说明。这里逐字段显式读写，不用 WriteVec3 的
// 「整结构体 memcpy」写法 —— 线上格式不该依赖结构体是否被 padding。
void ChangeDimension::Deserializ(const std::vector<unsigned char>& pack) {
    BinaryReader br(pack.data(), pack.size(), BinaryReader::borrow);
    Dimension = static_cast<int32_t>(br.ReadZigZag32());   // dimension: zigzag32
    Position.x = br.ReadFloat();                           // position: vec3f
    Position.y = br.ReadFloat();
    Position.z = br.ReadFloat();
    bool respawn = false;
    br.ReadBool(respawn);
    Respawn = respawn;
    // 可选段：bool 前缀 + lu32。缺这段的实现在这里会少读一个字节，
    // 虽然它已是报文末尾（不影响其它字段），但回执需要这个值。
    bool has = false;
    br.ReadBool(has);
    HasLoadingScreenID = has;
    if (has) {
        LoadingScreenID = br.ReadUInt32();
    }
}

std::vector<unsigned char> ChangeDimension::Serializ() {
    BinaryWriter bw(32);
    bw.WriteVarUInt32(ID());
    bw.WriteVarInt32(Dimension);        // zigzag32
    bw.WriteFloat(Position.x);
    bw.WriteFloat(Position.y);
    bw.WriteFloat(Position.z);
    bw.WriteBool(Respawn);
    bw.WriteBool(HasLoadingScreenID);
    if (HasLoadingScreenID) {
        bw.WriteUInt32(LoadingScreenID);
    }
    return bw.vect();
}
