#pragma once
#include "PacketBase.h"
class PlayStatus :
    public PacketBase
{
public:
	uint32_t ID() const override;
	void Deserializ(const std::vector<unsigned char>& pack) override;
	int32_t Status = 0;
};

