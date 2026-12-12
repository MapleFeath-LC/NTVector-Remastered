#pragma once
#include "PacketBase.h"
#include <cstring>
class SettingsCommand :
	public PacketBase
{
public:
	uint32_t ID() const override;
	std::vector<unsigned char> Serializ() override;
	std::string command;
	bool SuppressOutput = false;
};

