#pragma once
#include "PacketBase.h"
class PyRpc :
    public PacketBase
{
public:
	uint32_t ID() const override;
	void Deserializ(const std::vector<unsigned char>& pack) override;
	std::vector<unsigned char> Serializ() override;
	bool unknow = true;
	std::string rpcdata;
	unsigned int RpcHeader = 0;
	bool unknow2 = false;
};

