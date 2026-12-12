#pragma once
#include "PacketBase.h"
class ClientToServerHandshake :
    public PacketBase
{
public:
	uint32_t ID() const override;
	std::vector<unsigned char> Serializ() override;
};

