#include "Transfer.h"

uint32_t Transfer::ID() const
{
    return IDTransfer;
}

std::vector<unsigned char> Transfer::Serializ()
{
    BinaryWriter bw(32);
    bw.WriteVarUInt32(ID());
    bw.WriteStringUTF(ServerAddress);
    bw.WriteUInt16(Port);          // lu16（小端）
    bw.WriteBool(ReloadWorld);
    return bw.vect();
}

void Transfer::Deserializ(const std::vector<unsigned char>& pack)
{
    BinaryReader br(pack.data(), pack.size(), BinaryReader::borrow);
    br.ReadStringUTF(ServerAddress);
    Port = br.ReadUInt16();
    br.ReadBool(ReloadWorld);
}
