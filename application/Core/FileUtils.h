#pragma once
#include <iostream>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cerrno>
#include <sys/stat.h>   // struct stat / ::stat（renameFile 覆盖前判断目标是否存在）
#include "Logger.h"

#ifdef _WIN32
#include <direct.h>
#include <windows.h>
#define GETCWD _getcwd
#define GETCWD_BUFFER_MAX _MAX_PATH
#else
#include <unistd.h>
#define GETCWD getcwd
#define GETCWD_BUFFER_MAX 1024
#endif

using namespace std;

class FileUtils {
public:
    // 读整个文件到 char 缓冲（新版新增）。
    // 新版此处用 throw std::runtime_error 报错；本工程既有风格是「读失败即返回空」，
    // 且调用方都是文件读，故改为返回空 vector，避免异常穿过调用链。
    static std::vector<char> readFileBinary(const std::string& filePath) {
        std::ifstream file(filePath, std::ios::binary | std::ios::ate);  // 打开文件并定位到末尾
        if (!file.is_open()) {
            return std::vector<char>();
        }

        // 获取文件大小
        std::streamsize size = file.tellg();
        // S31：ios::ate 下 tellg() 失败返回 -1；负数转 size_t 会变成天文数字，
        // 直接抛 length_error / bad_alloc（可穿出 Python 扩展边界触发 terminate）。
        if (size < 0) {
            return std::vector<char>();
        }
        file.seekg(0, std::ios::beg);  // 回到文件开头
        if (!file.good()) {
            return std::vector<char>();
        }

        // 读取整个文件到 vector
        std::vector<char> buffer((size_t)size);
        if (!file.read(buffer.data(), size)) {
            return std::vector<char>();
        }

        return buffer;
    }

    // 当前工作目录（新版新增）
    static std::string get_current_directory() {
        char buffer[GETCWD_BUFFER_MAX];

        if (GETCWD(buffer, sizeof(buffer)) != nullptr) {
            return std::string(buffer);
        }
        else {
            return "";  // 返回空字符串表示失败
        }
    }

    static std::string FileConetnt(const std::string& filePath) {
        std::ifstream file(filePath);
        if (!file.is_open()) {
            Logger::getInstance().log(LOG_ERROR,"The file does not: "+filePath);
            return string();
        }

        // 一次性读取整个文件到字符串
        std::string content((std::istreambuf_iterator<char>(file)),
            std::istreambuf_iterator<char>());
        return content;
    }
    static std::vector<uint8_t> readFileToBinary(const std::string& filePath) {
        // 以二进制模式读文件
        std::ifstream file(filePath, std::ios::binary | std::ios::ate);

        if (!file.is_open()) {
            return std::vector<uint8_t>();
        }

        // 获取文件大小
        std::streamsize size = file.tellg();
        // S31：同 readFileBinary —— tellg() 失败（-1）不能当长度用。
        if (size < 0) {
            return std::vector<uint8_t>();
        }
        file.seekg(0, std::ios::beg);
        if (!file.good()) {
            return std::vector<uint8_t>();
        }

        // 预分配足够大的 vector 来存储文件内容
        std::vector<uint8_t> buffer((size_t)size);

        // 读取整个文件到 vector 中
        if (!file.read(reinterpret_cast<char*>(buffer.data()), size)) {
            return std::vector<uint8_t>();
        }

        return buffer;
    }
    // 保持我方原有语义：仅做一次是否能打开的探测（不做路径规范校验）
    static bool fileExists(const std::string& filename) {
        std::ifstream file(filename);
        return file.good();
    }

    // 新版新增：带路径合法性预检的文件存在性检查
    static bool safeFileCheck(const std::string& filename) {
        // 检查文件名是否有效
        if (filename.empty()) {
            return false;
        }

        // 检查文件名长度。
        // ⚠ 260 是 Windows 的 MAX_PATH，不能对 Linux/Android 生效：那边 PATH_MAX 是
        // 4096，一条 300 字符的合法路径会被误判为非法而无法加载。按平台取上限。
#ifdef _WIN32
        constexpr size_t kPathLimit = 260;          // MAX_PATH
#else
        constexpr size_t kPathLimit = 4096;         // POSIX PATH_MAX
#endif
        if (filename.length() > kPathLimit) {
            return false;
        }

        // 检查非法字符。
        // 「..」在两个平台上都是路径穿越，一律拒绝。
        // 但「//」只在 Windows 上有问题（UNC 前缀）；POSIX 明确规定开头之外的
        // 多个连续斜杠等价于单个斜杠，是合法写法 —— 不能一刀切拒绝。
        if (filename.find("..") != std::string::npos) {
            return false;
        }
#ifdef _WIN32
        if (filename.find("//") != std::string::npos) {
            return false;
        }
#endif

        try {
            std::ifstream file(filename);
            if (!file.is_open()) {
                // 检查具体错误
                if (errno == ENOENT) {
                    // 文件不存在 - 按正常情况处理
                    return false;
                }
                else if (errno == EACCES) {
                    return true; // 文件存在但无法访问
                }
                else {
                    return false;
                }
            }

            file.close();
            return true;

        }
        catch (const std::exception&) {
            return false;
        }
        catch (...) {
            return false;
        }
    }

    // 原子写入：先写入临时文件，再 rename 覆盖目标文件
    // 避免写入过程中崩溃导致文件损坏
    static bool safeWrite(const std::string& filePath, const std::string& content) {
        const std::string tmpPath = MakeTempPath(filePath);
        {
            std::ofstream out(tmpPath, std::ios::binary | std::ios::trunc);
            if (!out.is_open()) {
                return false;
            }
            out.write(content.data(), content.size());
            if (!out.good()) {
                out.close();
                std::remove(tmpPath.c_str());
                return false;
            }
            out.flush();
            if (!out.good()) {
                out.close();
                std::remove(tmpPath.c_str());
                return false;
            }
        }
        // 关闭后再 rename，确保数据已交给内核
        if (!renameFile(tmpPath, filePath)) {
            std::remove(tmpPath.c_str());
            return false;
        }
        return true;
    }

    static bool safeWrite(const std::string& filePath, const std::vector<uint8_t>& content) {
        const std::string tmpPath = MakeTempPath(filePath);
        {
            std::ofstream out(tmpPath, std::ios::binary | std::ios::trunc);
            if (!out.is_open()) {
                return false;
            }
            out.write(reinterpret_cast<const char*>(content.data()), content.size());
            if (!out.good()) {
                out.close();
                std::remove(tmpPath.c_str());
                return false;
            }
            out.flush();
            if (!out.good()) {
                out.close();
                std::remove(tmpPath.c_str());
                return false;
            }
        }
        if (!renameFile(tmpPath, filePath)) {
            std::remove(tmpPath.c_str());
            return false;
        }
        return true;
    }

private:
    // S42：进程内唯一的临时文件后缀（见 safeWrite 的说明）。
    static std::string MakeTempPath(const std::string& filePath) {
        static std::atomic<unsigned long long> seq{ 0 };
        const unsigned long long n = ++seq;
        char suffix[64];
        std::snprintf(suffix, sizeof(suffix), ".%llu.tmp", n);
        return filePath + suffix;
    }

    // 原子替换（尽最大努力）：把 from 改名成 to，覆盖已存在的 to。
    // ⚠ 两个平台的语义并不一样，不能像原实现那样写成两个完全相同的分支：
    //   · POSIX 的 rename() 在 to 已存在时**直接覆盖**，是原子的；
    //   · MSVC 的 rename() 在 to 已存在时**失败**（返回 -1，errno=EEXIST）。
    //     原先两个分支代码一模一样，却注释声称「Windows 用 ReplaceFile 原子替换」
    //     —— 注释与实现不符，且 Windows 上的覆盖写实际是失败的。
    //   这里补上正确的 Windows 分支：目标存在时先删除，再 rename。
    //   删除与改名之间的极短窗口内目标不存在，故只能做到「尽最大努力」而非严格原子；
    //   需要严格原子替换请用 MoveFileExW(MOVEFILE_REPLACE_EXISTING)。
    static bool renameFile(const std::string& from, const std::string& to) {
#ifdef _WIN32
        struct stat st{};
        if (::stat(to.c_str(), &st) == 0) {
            if (::remove(to.c_str()) != 0) {
                return false;
            }
        }
#endif
        return std::rename(from.c_str(), to.c_str()) == 0;
    }
};

// 新版新增：按行读取文件的轻量封装。
// 相对新版原文补了两处：file 成员初始化为 nullptr；OpenFile 补上缺失的 return true
// （原实现未打开成功也走「无返回值」路径，且析构会 delete 未初始化的指针）。
class FileStream {
public:
    std::ifstream* file = nullptr;
    bool OpenFile(const std::string& path) {
        file = new ifstream(path);
        if (!file->is_open()) {
            return false;
        }
        return true;
    }
    std::string ReadLine() {
        string result;
        if (file) {
            std::getline(*file, result);
        }
        return result;
    }
    bool eof() {
        return file ? file->eof() : true;
    }
    ~FileStream() {
        delete file;
    }
};
