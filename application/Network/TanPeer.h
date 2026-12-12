#pragma once

// Tan 传输服（RakNet）侧的裸连接：
//   · TanPeer —— 只收发的裸 RakNet 连接（Tan 自定义帧，0xFEE301 开头）。
//
// 本类原先在 Network/TanRoom.h 与 Network/TanLobby.cpp 各有一份**逐行等价**的实现
// （后者叫 RawRakPeer）。两份的 Start / WaitConnected / Send / Recv / Close 五个方法
// 去掉注释与空白后完全相同，差异只有类名。任何一处修正（例如放宽 SetTimeoutTime、
// 改 Recv 的成帧判据）都必须同步改两个 TU，漏改就出现两条语义不同的收发路径。
// 这里收敛成一份 header-only 实现，两个调用点共用。

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <string>

#include "Network/TanHostUtil.h"      // tanhost::Clock

#include <MessageIdentifiers.h>
#include <RakPeer.h>
#include <RakPeerInterface.h>
#include <RakNetTypes.h>
#include <RakSleep.h>

namespace tanhost {

class TanPeer {
public:
    ~TanPeer() { Close(); }

    bool Start(const std::string& ip, int port, int timeout_ms, std::string* err) {
        peer_ = new SLNet::RakPeer();
        SLNet::SocketDescriptor sd;
        SLNet::StartupResult sr = peer_->Startup(1, &sd, 1);
        if (sr != SLNet::RAKNET_STARTED) {
            if (err) *err = "RakNet Startup 失败，result=" + std::to_string((int)sr);
            Close();
            return false;
        }
        peer_->SetMaximumIncomingConnections(0);
        // 连接超时不能太短：房主世界加载期间 Tan 传输服可能长时间没有数据包，
        // SLikeNet 若在 8s 内收不到任何包会直接判连接丢失（表现为「无法加入」）。
        // 这里统一放宽到 180s，并开启周期 ping 保持链路；真正的阶段超时由
        // WaitConnected/Recv 的 deadline 控制，不依赖 SLikeNet 的 timeout。
        // 进房成功后要等房主在游戏内同意加入，等待窗口最长 90s，必须大于它。
        peer_->SetTimeoutTime((unsigned int)(std::max)(timeout_ms, 180000),
                              SLNet::UNASSIGNED_SYSTEM_ADDRESS);
        peer_->SetOccasionalPing(true);
        SLNet::ConnectionAttemptResult cr = peer_->Connect(ip.c_str(), (unsigned short)port, nullptr, 0);
        if (cr != SLNet::CONNECTION_ATTEMPT_STARTED) {
            if (err) *err = "RakNet Connect 失败，result=" + std::to_string((int)cr);
            Close();
            return false;
        }
        return true;
    }

    bool WaitConnected(Clock::time_point deadline, std::string* err) {
        while (Clock::now() < deadline) {
            SLNet::Packet* p = peer_ ? peer_->Receive() : nullptr;
            if (!p) { RakSleep(1); continue; }
            bool accepted = false, failed = false;
            switch (p->data[0]) {
            case ID_CONNECTION_REQUEST_ACCEPTED:
                server_ = p->systemAddress;
                accepted = true;
                break;
            case ID_CONNECTION_ATTEMPT_FAILED:
            case ID_DISCONNECTION_NOTIFICATION:
            case ID_CONNECTION_LOST:
                failed = true;
                break;
            default:
                break;
            }
            peer_->DeallocatePacket(p);
            if (accepted) return true;
            if (failed) { if (err) *err = "RakNet 连接被拒绝/断开"; return false; }
        }
        if (err) *err = "RakNet 连接超时";
        return false;
    }

    bool Send(const std::string& frame) {
        if (!peer_ || server_ == SLNet::UNASSIGNED_SYSTEM_ADDRESS) return false;
        uint32_t id = peer_->Send(frame.data(), (int)frame.size(),
                                  MEDIUM_PRIORITY, RELIABLE_ORDERED, 0, server_, false);
        return id != 0;
    }

    // 收到一帧 Tan 数据（0xFEE301 开头）返回 true；超时/断开返回 false。
    bool Recv(std::string* frame, Clock::time_point deadline, std::string* err) {
        while (Clock::now() < deadline) {
            SLNet::Packet* p = peer_ ? peer_->Receive() : nullptr;
            if (!p) { RakSleep(1); continue; }
            bool got = false, dead = false;
            switch (p->data[0]) {
            case ID_DISCONNECTION_NOTIFICATION:
            case ID_CONNECTION_LOST:
            case ID_CONNECTION_ATTEMPT_FAILED:
                dead = true;
                break;
            default:
                if (p->length >= 3 && p->data[0] == 0xFE) {
                    frame->assign((const char*)p->data, p->length);
                    got = true;
                }
                break;
            }
            peer_->DeallocatePacket(p);
            if (got) return true;
            if (dead) {
                disconnected_ = true;
                if (err) *err = "Tan 连接已断开";
                return false;
            }
        }
        if (err) *err = "等待 Tan 响应超时";
        return false;
    }

    void Close() {
        if (peer_) {
            peer_->Shutdown(0);
            delete peer_;
            peer_ = nullptr;
        }
        server_ = SLNet::UNASSIGNED_SYSTEM_ADDRESS;
    }

    // 最近一次 Recv 是否因为连接断开而失败（区别于单纯超时）。
    bool Disconnected() const { return disconnected_; }

private:
    SLNet::RakPeerInterface* peer_ = nullptr;
    SLNet::SystemAddress server_ = SLNet::UNASSIGNED_SYSTEM_ADDRESS;
    bool disconnected_ = false;
};

} // namespace tanhost
