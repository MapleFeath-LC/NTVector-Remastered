#pragma once
#include "PacketBase.h"
class NeteaseJson :
    public PacketBase
{
public:
	uint32_t ID() const override;
	std::vector<unsigned char> Serializ() override;
	bool Unknow = false;			// 已不再序列化：原被当作 id=203 的 varint 高位字节
	string Json;
};

