#include "PyRpc.h"
#include "Logger.h"

uint32_t PyRpc::ID() const
{
    return IDPyRpc;
}

void PyRpc::Deserializ(const std::vector<unsigned char>& pack)
{
    BinaryReader br(pack.data(), pack.size(), BinaryReader::borrow);
    //unknow = br.ReadUInt8();
    const int lengt = br.ReadVarInt();
    // ReadVarInt 返回的是**有符号**值：负长度若直接转 size_t 会变成一个天文数字，
    // 再交给 std::string(nullptr, 巨值) 就是双重错误（越界 + 空指针解引用）。
    // 长度前缀全部来自不可信的服务端数据，这里同时设上限防超大分配。
    rpcdata.clear();
    if (lengt > 0 && lengt <= (1 << 20)) {
        const void* p = br.Read(static_cast<size_t>(lengt));
        if (p) {
            rpcdata.assign(static_cast<const char*>(p), static_cast<size_t>(lengt));
        }
    }
    RpcHeader = br.ReadUInt32();
}

std::vector<unsigned char> PyRpc::Serializ()
{
    int chainsize = (int)rpcdata.size();
    BinaryWriter bw(chainsize + 10);
    bw.WriteVarUInt32(ID());
    bw.WriteVarUInt(chainsize);
    bw.Write(rpcdata.data(), chainsize);
    bw.WriteUInt32(PyRpcClientID);
    return bw.vect();
}
