#include "PlayStatus.h"

uint32_t PlayStatus::ID() const
{
    return IDPlayStatus;
}

void PlayStatus::Deserializ(const std::vector<unsigned char>& pack)
{
    BinaryReader br(pack.data(), pack.size(), BinaryReader::borrow);
    Status = br.ReadUInt32_Big();
}
