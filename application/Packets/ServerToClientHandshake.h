#pragma once
#include "PacketBase.h"
class ServerToClientHandshake :
    public PacketBase
{
public:
	uint32_t ID() const override;
	void Deserializ(const std::vector<unsigned char>& pack) override;
	string JWT;
};

