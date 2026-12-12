#pragma once
// 命令方块中继的「执行回显窗口」。
// 命令方块执行 /fill、/say 之类时，客户端会收到 Text 包（非聊天类型），
// 中继在「写入 → 保持开启 → 复位」这几百毫秒里按时间戳把它们捞回来，
// 当作这条命令的近似 OutputMessages（真正的 CommandOutput 包只有 AI 通道才有）。
//
// 放在 Core 而不是 Python 层，是为了让 CallbackManager 能直接喂数据，
// 不需要 Core 反过来依赖 Python 扩展。

#include <string>
#include <vector>
#include <cstdint>

namespace CmdRelayText {

int64_t NowMs();

// CallbackManager::onText 里调用：只该喂命令类回显（advMode. 与玩家聊天由调用方过滤）。
void Push(const std::string& text);

// 取 [sinceMs, now] 窗口内的最多 maxCount 条（取走后不再重复返回）。
void TakeSince(int64_t sinceMs, size_t maxCount, std::vector<std::string>& out);

void Clear();

}  // namespace CmdRelayText
