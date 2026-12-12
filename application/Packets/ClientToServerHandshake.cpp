#include "ClientToServerHandshake.h"

uint32_t ClientToServerHandshake::ID() const
{
    return IDClientToServerHandshake;
}

std::vector<unsigned char> ClientToServerHandshake::Serializ()
{
    BinaryWriter bw(1);
    bw.WriteVarUInt32(ID());
    return bw.vect();
}
