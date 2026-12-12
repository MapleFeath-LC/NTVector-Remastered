#include "ServerToClientHandshake.h"

namespace {
// JWT 长度上限（1 MiB）：长度前缀来自不可信的服务端数据，既要防越界的空指针
// 解引用，也要防「声称超大长度」诱发的巨型分配。
constexpr uint32_t kMaxJwtLen = 1 << 20;
}

uint32_t ServerToClientHandshake::ID() const
{
    return IDServerToClientHandshake;
}

void ServerToClientHandshake::Deserializ(const std::vector<unsigned char>& pack)
{
    BinaryReader br(pack.data(), pack.size(), BinaryReader::borrow);
    const uint32_t l = br.ReadVarInt();
    // BinaryReader::Read() 越界时返回 nullptr（size==0 时同样返回 nullptr），
    // 直接构造 std::string(nullptr, l) 是未定义行为 —— 一个截断的握手包就能崩进程。
    if (l == 0 || l > kMaxJwtLen) {
        JWT.clear();
        return;
    }
    const void* p = br.Read(l);
    if (!p) {
        JWT.clear();
        return;
    }
    JWT.assign(static_cast<const char*>(p), l);
}
