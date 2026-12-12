#include "SettingsCommand.h"

uint32_t SettingsCommand::ID() const
{
    return IDSettingsCommand;
}

std::vector<unsigned char> SettingsCommand::Serializ()
{
    // 高频下发路径：避免 BinaryWriter 的二次分配与整体复制。
    // 线格式（settings_command.go）：Varuint32(ID) String(CommandLine) Bool(SuppressOutput)。
    // ID = 140 的 varuint 是 2 字节（8C 01），**没有**独立的「命令类型」字节。
    const size_t chainsize = command.size();
    unsigned char idBuf[5] = {0};
    const size_t idLen = BinaryWriter::uint_to_varint((uint64_t)IDSettingsCommand, idBuf);
    const size_t varintLen = BinaryWriter::calculateVarintSizeFast((uint32_t)chainsize);

    std::vector<unsigned char> out;
    out.resize(idLen + varintLen + chainsize + 1);

    unsigned char* p = out.data();
    std::memcpy(p, idBuf, idLen);
    p += idLen;
    p += BinaryWriter::uint_to_varint((uint64_t)chainsize, p);
    if (chainsize > 0) {
        std::memcpy(p, command.data(), chainsize);
        p += chainsize;
    }
    *p = (unsigned char)SuppressOutput;

    return out;
}
