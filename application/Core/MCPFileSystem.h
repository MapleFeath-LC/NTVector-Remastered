#pragma once
#include <stdio.h>
#include <vector>
#include <map>
#include "MCPHash.h"
struct MCPHeader
{
    unsigned int signature;
	int timestamp;
	int timestamp2;
    unsigned int dir_table_offset;
    unsigned int file_table_offset;
    unsigned int stream_offset;
};
// NOTE: 原来是 `const struct MCPFile`。C++ 不允许对类型说明符加 const
// （MSVC 只当作 warning 忽略，g++/clang 直接报 error），Termux 上会编译失败。
struct MCPFile
{
	char* m_buf;
	unsigned int m_len;
	unsigned int m_origin_len;
};
struct FileEntry
{
	int file_id;
	unsigned int offset;
	unsigned int length;
	unsigned int origin_len;
};
struct DirectoryEntry
{
    int dir_id;
    unsigned int offset;
	unsigned int count;
};
// NOTE on ownership: no destructor on purpose. Copies share the same FILE*
// (PythonRuntime::m_file_system = PublicMCP, mod_file_system_map.insert) and the
// stream is intentionally leaked. Adding a destructor that fclose()s m_fp would
// immediately dangle every copy still holding that stream: switch to shared/moved
// ownership first.
class MCPFileSystem
{
public:
	MCPFileSystem();
	MCPFileSystem(const char *filename);
	std::vector<uint8_t> Open(const char* filename);
private:
	void _Init(const char *filename);
	bool _PrepareFileEntries(int dir_id);
	FILE * m_fp;
	long long m_file_size;
	long double m_timestamp;
	unsigned int m_dir_table_offset;
	unsigned int m_file_table_offset;
	unsigned int m_stream_offset;
	std::vector<DirectoryEntry> m_dir_table;
	std::map<int, std::vector<FileEntry>> m_file_table;
};

