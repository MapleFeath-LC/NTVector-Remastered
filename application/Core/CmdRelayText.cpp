#include "CmdRelayText.h"

#include <chrono>
#include <deque>
#include <mutex>

namespace CmdRelayText {

namespace {
std::mutex gLock;
std::deque<std::pair<int64_t, std::string>> gBuf;
// 上限只是防止「中继没开时」长期驻留：中继自己取数很快，正常不会接近这个量。
const size_t kMaxKeep = 256;
const size_t kMaxText = 200;   // 单条截断长度：回显可能带整片 fill 统计，没必要全留
}  // namespace

int64_t NowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

void Push(const std::string& text) {
    if (text.empty()) return;
    int64_t now = NowMs();
    std::string line = text.size() > kMaxText ? text.substr(0, kMaxText) : text;
    std::lock_guard<std::mutex> lk(gLock);
    gBuf.emplace_back(now, std::move(line));
    while (gBuf.size() > kMaxKeep) gBuf.pop_front();
}

void TakeSince(int64_t sinceMs, size_t maxCount, std::vector<std::string>& out) {
    std::lock_guard<std::mutex> lk(gLock);
    std::deque<std::pair<int64_t, std::string>> keep;
    for (auto& row : gBuf) {
        if (row.first >= sinceMs && out.size() < maxCount) {
            out.push_back(row.second);
        } else {
            keep.push_back(row);
        }
    }
    gBuf.swap(keep);
}

void Clear() {
    std::lock_guard<std::mutex> lk(gLock);
    gBuf.clear();
}

}  // namespace CmdRelayText
