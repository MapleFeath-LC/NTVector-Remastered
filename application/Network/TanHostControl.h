#pragma once

// 房主控制文件模块（启动器 -> 房主进程的一次性指令）。
//   轮询工作目录下的 tan_host.* 控制文件并执行，执行后删除文件：

#include <string>

namespace tanhost {

class HostServer;

struct HostControlState {
    bool auto_transfer_on = false;   // 上一轮的主动转服开关（只在变化时下发）
    bool stop_requested = false;     // 收到 tan_host.stop
};

// 读取并执行一轮控制指令；返回 true = 请求停止房间。
bool PollHostControls(HostServer& server, HostControlState* state);

} // namespace tanhost
