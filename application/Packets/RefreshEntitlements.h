#pragma once
#include "PacketBase.h"

class RefreshEntitlements : public PacketBase {
public:
    uint32_t ID() const override { return IDRefreshEntitlements; }
    void Deserializ(const std::vector<unsigned char>& pack) override;
    std::vector<unsigned char> Serializ() override;
};
