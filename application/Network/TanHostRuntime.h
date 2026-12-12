#pragma once

// 房主进程写给启动器的现场文件，以及控制台输出。
// 这些函数同时被 TanHost.cpp（入口）、TanHostServer.cpp（状态机）、TanRoom.cpp 使用，
// 因此集中到一个链接单元里，避免每个模块各写一份、文件锁互不相干。

#include <string>

#include <json/json.h>

namespace tanhost {

// 与 tan_lobby.status 同格式：覆盖写「当前走到哪一步」。
void WriteHostStatus(const std::string& stage, const std::string& detail);

// 覆盖写一个 JSON 现场文件（启动器读取）。
void WriteJsonFile(const char* name, const Json::Value& v);

// 结构化结果（面向启动器）：ok / phase / room_id / error / outcome。
void WriteHostResult(const Json::Value& v);

void WriteFailResult(const std::string& outcome, const std::string& error,
                     const Json::Value* extra = nullptr);

void HostPrint(const std::string& s);

} // namespace tanhost
