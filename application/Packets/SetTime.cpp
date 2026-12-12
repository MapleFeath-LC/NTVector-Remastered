#include "SetTime.h"

// 服务端权威游戏刻计数（见头文件线格式说明）。
// 用 ReadZigZag32()：协议定义为 zigzag32，而 ReadVarInt32() 是纯 LEB128，二者不互逆。
void SetTime::Deserializ(const std::vector<unsigned char>& pack) {
    BinaryReader br(pack.data(), pack.size(), BinaryReader::borrow);
    Time = static_cast<int32_t>(br.ReadZigZag32());
}
