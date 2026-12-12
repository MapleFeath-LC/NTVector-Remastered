#pragma once
#include "PacketBase.h"
class ClientCacheStatus :
    public PacketBase
{
public:
	uint32_t ID() const override;
	std::vector<unsigned char> Serializ() override;
	bool Enabled = false;			// 真正的 enabled 位，随包头 varint 之后写出
};

