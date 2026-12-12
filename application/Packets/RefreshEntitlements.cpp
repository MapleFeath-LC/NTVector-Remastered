#include "RefreshEntitlements.h"

void RefreshEntitlements::Deserializ(const std::vector<unsigned char>& pack) {
    // Empty packet, no data to read
    (void)pack;
}

std::vector<unsigned char> RefreshEntitlements::Serializ() {
    BinaryWriter bw(2);
    bw.WriteVarUInt32(ID());
    return bw.vect();
}
