#include "ClientCacheStatus.h"

uint32_t ClientCacheStatus::ID() const
{
    return IDClientCacheStatus;
}

std::vector<unsigned char> ClientCacheStatus::Serializ()
{
	BinaryWriter Write(3);
	Write.WriteVarUInt32(ID());
	Write.WriteBool(Enabled);
	return Write.vect();
}
