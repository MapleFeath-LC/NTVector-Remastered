#pragma once

//  PathUtf8 —— filesystem::path 与 UTF-8 窄字符串的互转（header-only）
//  Windows 下 fs::path::string() 按 ACP（活动代码页）转窄字节：中文插件目录在

#include <filesystem>
#include <string>

namespace pathutf8 {

inline std::string PathToUtf8(const std::filesystem::path& p) {
#if defined(__cpp_lib_char8_t)
    const std::u8string u8 = p.u8string();
    return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
#else
    return p.u8string();
#endif
}

inline std::filesystem::path PathFromUtf8(const std::string& s) {
    if (s.empty()) return std::filesystem::path();
#if defined(__cpp_lib_char8_t)
    return std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(s.data()), s.size()));
#else
    return std::filesystem::u8path(s);
#endif
}

} // namespace pathutf8
