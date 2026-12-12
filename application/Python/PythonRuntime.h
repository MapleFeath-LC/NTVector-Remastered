#pragma once
#include <vector>
#include <Python.h>
#include <string>
#include "MCPFileSystem.h"
#include "Logger.h"
#include "raknet_wrapper.h"
#include "aes_ecb_wrapper.h"
#include "websocket_wrapper.h"
#include "ZlibCompress.h"
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wregister"
#endif
#if defined(_MSC_VER)
// rotormodule.c 使用 register 存储类；C++17 起该关键字被移除，MSVC 在 /std:c++20 下
// 每个 register 都报 C5033。仅在此 include 周围抑制，不影响其他文件。
#pragma warning(push)
#pragma warning(disable : 5033)
#endif
#include "rotormodule.c"
#if defined(_MSC_VER)
#pragma warning(pop)
#endif
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif
#include "chacha_wrapper.h"
#include "ConfigLoader.h"
#include "PythonUtils.h"
#include "StringSplitUtils.h"

#define VANILLA_MCP "vanilla.mcp"
class PythonRuntime
{
public:
	static std::string m_script_path;
	static std::map<std::string, MCPFileSystem> mod_file_system_map;
	static MCPFileSystem m_file_system;
	static std::vector<uint8_t> m_last_file;
	static std::string m_last_filename;
	static int runMethod(
		PyObject* object,
		const char* method_name,
		const char* result_format,
		void* result,
		const char* args_format,
		...);
	// 契约：调用方必须已持有 GIL；本接口内部不做 PyGILState_Ensure。
	static int runMethodNoGIL(
		PyObject* object,
		const char* method_name,
		const char* result_format,
		void* result,
		const char* args_format,
		...);
	static int getGlobal(
		const char* module_name,
		const char* var_name,
		PyObject** result);
	// 契约：调用方必须已持有 GIL；本接口内部不做 PyGILState_Ensure。
	static int getGlobalNoGIL(
			const char* module_name,
			const char* var_name,
			PyObject** result);
	static std::vector<uint8_t> openFile(const std::string& fullname);
	static int convertResult(PyObject* py_res, const char* result_format, void* result);
	static int convertResultNoGIL(PyObject* py_res, const char* result_format, void* result);
	static void startUp();
	static void initModules();
};

