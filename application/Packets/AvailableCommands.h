#pragma once
#include "PacketBase.h"
#include <string>
#include <vector>

class AvailableCommands : public PacketBase {
public:
    uint32_t ID() const override { return IDAvailableCommands; }
    void Deserializ(const std::vector<unsigned char>& pack) override;
    std::vector<unsigned char> Serializ() override;
    std::string RawData;
    bool Last = false;
};
