#pragma once
#include <cstdint>
#include <cstddef>
#include <string>

//  ServerPacketTrace —— 服务端入站包全量记录（断线取证用）
//
//  目的：被服务端踢出时，事后能看清「断线前服务端到底发了什么」。
//  记录点只有一个：ConnectInstance::HandlePacket 解出 packetid 之后、任何分发之前，
//  因此无论包有没有 Python 监听者、解析是否抛异常，都会先落一行。
//
//  默认**关闭**（诊断类功能统一 opt-in）；`--server-trace` 开启。
//  写盘在独立线程，收包线程只做「拼一行字符串 + 入队」，队列满则丢弃并计数，
//  绝不阻塞接收热路径。文件上限 64 MiB，到顶后自动封口。
namespace ServerPacketTrace {

// 记录一个入站包（任意线程可调；关闭/封口后只剩一次原子判断）
void Record(uint32_t packetId, const uint8_t* payload, size_t size);

// 记录一个**出站**包（同一份文件，行首标 tx）。idHint 传 0 时从数据里解 varint 包头。
// 断线报 "readNoHeader failed! packetId: N" 时必须能看到我方实际发出的字节。
void RecordTx(uint32_t idHint, const uint8_t* data, size_t size);

// 记录一个**已分帧批量**出站（WriteFramedBatch）。首字节是帧长不是包号。
void RecordTxFramed(const uint8_t* data, size_t size);

// 收到 Disconnect(5) 时写一条尾注（reason / 枚举名 / message），并立即落盘。
// 可在两个断线回调里各调一次；重复调用只会重复写尾注，不影响记录本身。
void MarkDisconnect(int reason, const std::string& reasonName, const std::string& message);

} // namespace ServerPacketTrace
