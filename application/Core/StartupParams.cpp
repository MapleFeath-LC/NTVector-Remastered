#pragma once
#include "StartupParams.h"
#include <string>
#include <vector>
#include <mutex>

std::string Params::HostNethernetId;
std::string Params::FromNethernetId;
std::vector<std::string> Params::params;
std::string Params::ServerIP;
int Params::ServerPort;
std::string Params::MD5Token;
std::string Params::AuthEntityId;

// token / entity_id 的跨线程访问口（见 StartupParams.h 的说明）。
// 匿名命名空间：唯一的锁实例只在本编译单元内可见。
namespace {
std::mutex g_authIdentityMutex;
}

std::string Params::GetToken() {
    std::lock_guard<std::mutex> lock(g_authIdentityMutex);
    return MD5Token;
}
void Params::SetToken(const std::string& token) {
    std::lock_guard<std::mutex> lock(g_authIdentityMutex);
    MD5Token = token;
}
std::string Params::GetAuthEntityId() {
    std::lock_guard<std::mutex> lock(g_authIdentityMutex);
    return AuthEntityId;
}
void Params::SetAuthEntityId(const std::string& entityId) {
    std::lock_guard<std::mutex> lock(g_authIdentityMutex);
    AuthEntityId = entityId;
}
std::string Params::DisplayName;
std::string Params::UserID;
std::string Params::TanJoinInfo;
bool Params::DumpPythonApi = false;
std::string Params::TanHostInfo;
std::string Params::SignalingSeedB64;
std::string Params::SignalingTicketB64;
std::string Params::EngineVersion;
std::string Params::PatchVersion;
std::string Params::GameVersion;
std::string Params::AuthServerUrl;
std::string Params::NeteaseServerID;
std::string Params::Expand;
std::string Params::plugin_dir;
bool Params::g79;
bool Params::disout;
bool Params::logger;
// 由 application.cpp 的 --logger[=all|error] 解析，解析收口处同步进 Logger。
LogLevelLogic::Level Params::logLevel = LogLevelLogic::Level::All;
// 由 application.cpp 的 --verbose 解析，解析收口处同步进 Logger（独立维度，不被 initialize 冲掉）。
bool Params::logVerbose = false;
bool Params::textTrace = false;   // --text-trace：默认关闭（见 StartupParams.h）
bool Params::serverTrace = false; // 入站包全量记录：默认关闭，--server-trace 开启
bool Params::serverTraceFull = false; // 不限流（--server-trace-full）；默认按包号限流
bool Params::script_mcp;
bool Params::AutoAuthInput = false;   // A3：默认关心跳（--auto_auth_input 或 enable_auth_input() 才开）
bool Params::RequestChunkRadius;
bool Params::dislog;
// 由 application.cpp 的 --impl=cpp|python 解析，extra_callbacks 在解析收口处派生。
Params::ImplMode Params::impl = Params::ImplMode::Cpp;
bool Params::extra_callbacks;
// 两者都只由 Python 侧函数 tools.pos_sync / tools.pos_gravity 热切换。
bool Params::pos_sync = true;
bool Params::pos_gravity = false;
// 三个都只由 Python 侧 tools.fly_* 热切换，没有命令行参数。
std::atomic<bool> Params::fly_enabled{ false };
std::atomic<bool> Params::fly_heartbeat_owned{ false };
int  Params::fly_raw_flags_mode = 0;
long long Params::PlayerEntityID;
int Params::launcher_port;
// S30：跨线程退出请求（见 StartupParams.h 的说明），默认未请求。
std::atomic<bool> Params::exitRequested{ false };
std::atomic<int>  Params::exitCode{ 0 };
int Params::netCheckIntervalSec = 0;