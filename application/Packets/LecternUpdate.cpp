#include "LecternUpdate.h"

uint32_t LecternUpdate::ID() const
{
    return IDLecternUpdate;
}

std::vector<unsigned char> LecternUpdate::Serializ()
{
    BinaryWriter bw(32);

    bw.WriteVarUInt32(ID());

    // ⚠ 顺序 = page, page_count, position（不是「先位置后数据」）
    bw.WriteUInt8(Page);
    bw.WriteUInt8(PageCount);
    pkt_io::WriteBlockPos(bw, Position);

    return bw.vect();
}
