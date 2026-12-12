#include "Network/TanHostRuntime.h"

#include <cstdio>
#include <mutex>

namespace tanhost {

namespace {
// 所有现场文件共用一把锁：WriteHostStatus 与 WriteJsonFile 不能互相撕裂。
std::mutex g_host_file_mutex;
} // namespace

void WriteHostStatus(const std::string& stage, const std::string& detail) {
    std::lock_guard<std::mutex> lk(g_host_file_mutex);
    FILE* f = std::fopen("tan_host.status", "wb");
    if (!f) return;
    std::fprintf(f, "stage=%s\ndetail=%s\n", stage.c_str(), detail.c_str());
    std::fclose(f);
}

void WriteJsonFile(const char* name, const Json::Value& v) {
    Json::StreamWriterBuilder b;
    b["indentation"] = "";
    const std::string s = Json::writeString(b, v);
    std::lock_guard<std::mutex> lk(g_host_file_mutex);
    FILE* f = std::fopen(name, "wb");
    if (!f) return;
    std::fwrite(s.data(), 1, s.size(), f);
    std::fclose(f);
}

void WriteHostResult(const Json::Value& v) { WriteJsonFile("tan_host.result", v); }

void WriteFailResult(const std::string& outcome, const std::string& error,
                     const Json::Value* extra) {
    Json::Value r;
    r["ok"] = false;
    r["outcome"] = outcome;
    r["error"] = error;
    if (extra && extra->isObject()) {
        for (const auto& k : extra->getMemberNames()) {
            r[k] = (*extra)[k];
        }
    }
    WriteHostResult(r);
}

void HostPrint(const std::string& s) {
    std::printf("[TanHost] %s\n", s.c_str());
    std::fflush(stdout);
}

} // namespace tanhost
