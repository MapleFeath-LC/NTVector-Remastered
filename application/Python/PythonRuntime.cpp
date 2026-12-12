// windows.h 必须在本 TU 最先包含：让 Windows SDK 头在 using namespace std; 之前解析，
// 否则 SDK 的 byte typedef 会与 C++17 std::byte 冲突。
// 非 Windows 平台无 windows.h，本文件其余部分已在 _WIN32 分支内。
#ifdef _WIN32
#include <windows.h>
#endif
// _putenv_s / setenv：向 Python 层同步 VECTOR_PLUGIN_DIR。
#include <stdlib.h>
#ifndef _WIN32
#include <unistd.h>              // readlink("/proc/self/exe")
#endif
// Python 3.12 deprecates Py_SetPythonHome / Py_NoSiteFlag / Py_IgnoreEnvironmentFlag
// in favour of PyConfig, but the existing init flow relies on the legacy APIs.
// Treat the C4996 deprecation warning as a warning, not an error.
#ifdef _MSC_VER
#pragma warning(disable: 4996)
#endif
#include "PythonRuntime.h"
#include "PythonApi.h"
#include "fopmodule.h"
#include "TanGame.h"
#include "utility.h"
#include "setting.h"
#include "mod_log.h"
#include "engine.h"
#include "pkt_module.h"
#include "Logger.h"
#include "ImplSwitch.h"          // ImplSwitchLogic::PythonLauncherNeeded（--impl 派生判据）

#include <filesystem>
#include <fstream>
#include <cstdio>
#include <string>

#include "MPayWrapper.h"
#include "py_neolib.h"
#include "py_tooldelta.h"
#include "py_prism.h"
extern "C" PyObject* PyInit_easy_utils(void);
// 通用模块（实现见 Python/PythonToolsWrapper.cpp）：统一放各类通用能力/运行时查询，
// 当前含 [net] 网络链路（采样与报告格式在 Network/LinkStats.cpp，与命令行 --netcheck
// 共用）与 [sys] 运行环境。以后新增的通用功能也加在这里，不再单开扩展模块。
// ⚠ 网络域读的是**本程序当前所连的游戏服务端**的链路统计，不是对外网做探测。
extern "C" PyObject* PyInit_tools(void);

namespace fs = std::filesystem;

// 内嵌兼容层：由 tools/gen_python_compat_bundle.py 从 python_compat/ 生成。
// 部署包里没有 python_compat/ 目录时，直接把这份 zip 解包到 plugin_data/cache
// 再 import，实现单 exe 发布；存在磁盘目录时仍优先用磁盘（便于调试/热更新）。
extern const unsigned char kPythonCompatZip[];
extern const size_t kPythonCompatZipSize;

// 是否存在 <root>/python_compat/__init__.py（root 为本地窄字符路径）
static bool HasCompatPackage(const std::string& root)
{
    std::error_code ec;
    const fs::path init = fs::path(root) / "python_compat" / "__init__.py";
    return fs::exists(init, ec) && !ec;
}

// 内嵌 zip 的 FNV-1a 指纹：兼容层更新后缓存目录自动换新，不会用到旧文件
static std::string CompatBundleHash()
{
    unsigned long long h = 1469598103934665603ULL;
    for (size_t i = 0; i < kPythonCompatZipSize; ++i) {
        h ^= static_cast<unsigned long long>(kPythonCompatZip[i]);
        h *= 1099511628211ULL;
    }
    char buf[32] = { 0 };
#ifdef _MSC_VER
    sprintf_s(buf, sizeof(buf), "%016llx", h);
#else
    snprintf(buf, sizeof(buf), "%016llx", h);
#endif
    return std::string(buf);
}

// 把内嵌 zip 解包到 plugin_data/cache/python_compat_<指纹>/；返回搜索根目录
static std::string ExtractEmbeddedCompat()
{
    const std::string hash = CompatBundleHash();
    const std::string cache_root = "plugin_data/cache";
    const std::string cache_dir = cache_root + "/python_compat_" + hash;
    if (HasCompatPackage(cache_dir)) return cache_dir;

    std::error_code ec;
    fs::create_directories(fs::path(cache_dir), ec);
    const std::string zip_path = cache_root + "/python_compat_" + hash + ".zip";
    if (!fs::exists(fs::path(zip_path), ec)) {
        std::ofstream fp(zip_path.c_str(), std::ios::binary | std::ios::trunc);
        if (!fp) {
            LOG(LOG_ERROR, "[PythonRuntime] cannot write ", zip_path);
            return std::string();
        }
        fp.write(reinterpret_cast<const char*>(kPythonCompatZip),
                 static_cast<std::streamsize>(kPythonCompatZipSize));
        fp.close();
        if (!fp) return std::string();
    }

    // 用 Python 自带 zipfile 解包（stdlib，不引入额外依赖）
    PyObject* zip_mod = PyImport_ImportModule("zipfile");
    if (!zip_mod) { PyErr_Clear(); return std::string(); }
    PyObject* archive = PyObject_CallMethod(zip_mod, "ZipFile", "s", zip_path.c_str());
    Py_DECREF(zip_mod);
    if (!archive) { PyErr_Clear(); return std::string(); }
    PyObject* result = PyObject_CallMethod(archive, "extractall", "s", cache_dir.c_str());
    Py_DECREF(archive);
    if (!result) {
        LOG(LOG_ERROR, "[PythonRuntime] extract embedded python_compat failed");
        PyErr_Print();
        return std::string();
    }
    Py_DECREF(result);

    if (!HasCompatPackage(cache_dir)) return std::string();
    LOG(LOG_SCRIPTING, "[PythonRuntime] python_compat unpacked from exe: ", cache_dir);
    return cache_dir;
}

// 兼容层搜索根：exe 同目录 > 当前目录 > exe 内嵌包
static std::string ResolveCompatRoot(const std::string& app_dir)
{
    if (HasCompatPackage(app_dir)) return app_dir;
    if (HasCompatPackage(".")) return ".";
    return ExtractEmbeddedCompat();
}

#ifdef _WIN32
// ACP(GBK) -> UTF-8：Python 的 sys.path 条目与文件系统编码均按 UTF-8 解释
static std::string AcpToUtf8(const std::string& acp)
{
    if (acp.empty()) return std::string();
    const int wlen = MultiByteToWideChar(CP_ACP, 0, acp.c_str(), (int)acp.size(), NULL, 0);
    if (wlen <= 0) return acp;
    std::wstring wide(wlen, L'\0');
    MultiByteToWideChar(CP_ACP, 0, acp.c_str(), (int)acp.size(), &wide[0], wlen);
    const int ulen = WideCharToMultiByte(
        CP_UTF8, 0, wide.c_str(), (int)wide.size(), NULL, 0, NULL, NULL);
    if (ulen <= 0) return acp;
    std::string utf8(ulen, '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), (int)wide.size(),
                        &utf8[0], ulen, NULL, NULL);
    return utf8;
}
#endif

// 本地窄字符路径 -> 可交给 Python 的 UTF-8 路径
static std::string NativePathToPythonUtf8(const std::string& path)
{
#ifdef _WIN32
    if (path != ".") return AcpToUtf8(path);
#endif
    return path;
}

// 安装 ToolDelta 经典插件兼容层（python_compat/ 与 Program.exe 同目录）。
// 找不到磁盘目录时回退到 exe 内嵌 zip；都没有则静默跳过，不影响原有插件。
static void InstallPluginCompat()
{
    std::string app_dir = ".";
#ifdef _WIN32
    char exe[MAX_PATH] = { 0 };
    DWORD n = GetModuleFileNameA(NULL, exe, MAX_PATH);
    if (n > 0) {
        std::string p(exe);
        size_t s = p.find_last_of("\\/");
        if (s != std::string::npos) app_dir = p.substr(0, s);
    }
#else
    char buf[4096] = { 0 };
    const ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n > 0) {
        std::string p(buf);
        const size_t s = p.find_last_of('/');
        if (s != std::string::npos) app_dir = p.substr(0, s);
    }
#endif

    const std::string compat_root = ResolveCompatRoot(app_dir);
    if (compat_root.empty()) return;   // 未部署兼容层且没有内嵌包

    PyObject* sys_path = PySys_GetObject("path");   // 借用引用
    if (!sys_path || !PyList_Check(sys_path)) return;
    const std::string root_utf8 = NativePathToPythonUtf8(compat_root);
    PyObject* py_dir = PyUnicode_DecodeFSDefault(root_utf8.c_str());
    if (py_dir) {
        // 已存在时不重复追加
        const int exists = PySequence_Contains(sys_path, py_dir);
        if (exists == 0) PyList_Append(sys_path, py_dir);
        else if (exists < 0) PyErr_Clear();
        Py_DECREF(py_dir);
    }

    PyObject* mod = PyImport_ImportModule("python_compat");
    if (!mod) {
        LOG(LOG_ERROR, "[PythonRuntime] import python_compat failed");
        PyErr_Print();
        return;
    }
    PyObject* result = PyObject_CallMethod(mod, "install", nullptr);
    if (result) {
        Py_DECREF(result);
        LOG(LOG_SCRIPTING, "[PythonRuntime] ToolDelta plugin compat installed");
    } else {
        LOG(LOG_ERROR, "[PythonRuntime] python_compat.install() failed");
        PyErr_Print();
    }
    Py_DECREF(mod);
}

// Point PYTHONHOME at the bundled python312/ directory next to Program.exe
// (CommunityBot-style deployment). Without this the embedded interpreter
// cannot find its stdlib once the exe is copied elsewhere.
#ifdef _WIN32
// 部署约定：完整 stdlib 在 exe 同目录的 python312/ 下
// （python312/Lib + python312/DLLs + python312/Lib/site-packages，
//  python312.dll 本身留在 exe 目录供导入库加载）。
// 抽成函数是因为「设置 PYTHONHOME」与「启动前预检」必须用同一条路径求值，
// 两处各算一遍迟早会漂。
static std::string BundledPythonHome()
{
    char exe[MAX_PATH] = { 0 };
    DWORD n = GetModuleFileNameA(NULL, exe, MAX_PATH);
    std::string home = "python312";
    if (n > 0) {
        std::string p(exe);
        size_t s = p.find_last_of("\\/");
        if (s != std::string::npos) home = p.substr(0, s) + "\\python312";
    }
    return home;
}
#endif

static void SetPythonHome()
{
#ifdef _WIN32
    const std::string home = BundledPythonHome();
    std::wstring whome;
    int wlen = MultiByteToWideChar(CP_ACP, 0, home.c_str(), -1, NULL, 0);
    if (wlen > 0) {
        whome.resize(wlen);
        MultiByteToWideChar(CP_ACP, 0, home.c_str(), -1, &whome[0], wlen);
        Py_SetPythonHome(whome.c_str());
    }
#else
    // POSIX（含 Android/Termux）：不设 PYTHONHOME，让 CPython 自己按
    // 编译期 prefix 找到系统 stdlib。
#endif
}

// 启动前预检 python312/ 是否就位。
//
static bool ProbeBundledPython()
{
#ifdef _WIN32
    const std::string probe = BundledPythonHome() + "\\Lib\\encodings\\__init__.py";
    std::error_code ec;
    if (fs::exists(probe, ec) && !ec) return true;
    std::fprintf(stderr,
        "\n[Python] 找不到 Python 运行时：%s\n"
        "[Python] 部署要求把 python312 目录（含 Lib/ 与 DLLs/）放在 Program.exe 的同目录树里：\n"
        "[Python]   <exe目录>\\python312\\Lib\\encodings\\__init__.py\n"
        "[Python] 请使用完整发布目录（Program.exe + python312.dll + python312/ + vanilla.mcp），\n"
        "[Python] 或运行 build_release.ps1 重新打包；只拷 Program.exe 是起不来的。\n",
        probe.c_str());
    std::fflush(stderr);
    return false;
#else
    // POSIX（含 Android/Termux）用系统 Python：stdlib 由 CPython 按编译期 prefix 定位，
    // 发行版的多版本布局可能把 prefix 放在任意位置，这里不做路径假设。
    return true;
#endif
}

// Register a freshly created Py3 module into sys.modules so `import name` works.
static void RegisterModule(PyObject* m, const char* name)
{
    if (m) {
        if (PyDict_SetItemString(PyImport_GetModuleDict(), name, m) < 0) {
            PyErr_Print();
        }
        Py_DECREF(m);
    }
    else {
        LOG(LOG_ERROR, "[PythonRuntime] initModules failed: ", name);
        PyErr_Print();
    }
}

std::string PythonRuntime::m_script_path;
std::map<std::string, MCPFileSystem> PythonRuntime::mod_file_system_map;
MCPFileSystem PythonRuntime::m_file_system;
std::vector<uint8_t> PythonRuntime::m_last_file;
std::string PythonRuntime::m_last_filename;
//std::vector<MCPFileSystem>  PythonRuntime::McpList;
int PythonRuntime::getGlobal(
	const char* module_name,
	const char* var_name,
	PyObject** result)
{
	LOG(LOG_SCRIPTING, "[PythonRuntime] getGlobal - Fetching '", var_name, "' from module '", module_name, "'");
	PyGILState_STATE oldstate = PyGILState_Ensure();

	// 加载指定的模块
	PyObject* module = PyImport_ImportModule(module_name);
	if (!module || PyErr_Occurred()) {
		LOG(LOG_ERROR, "[PythonRuntime] getGlobal - Failed to load module '", module_name, "'");
		fprintf(stderr, "Can't load \"%s\"\n", module_name);
		PyErr_Clear();
		PyGILState_Release(oldstate);
		return -1;
	}

	// 获取模块中的变量
	PyObject* attr = PyObject_GetAttrString(module, var_name);
	Py_DECREF(module);

	if (!attr || PyErr_Occurred()) {
		LOG(LOG_ERROR, "[PythonRuntime] getGlobal - Failed to get attribute '", var_name, "'");
		PyErr_Clear();
		PyGILState_Release(oldstate);
		return -1;
	}

	// 转换结果为所需类型并写回 result
	int ret = PythonRuntime::convertResult(attr, "O", result);
	LOG(LOG_SCRIPTING, "[PythonRuntime] getGlobal - Successfully retrieved '", var_name, "'");
	PyGILState_Release(oldstate);
	return ret;
}
int PythonRuntime::getGlobalNoGIL(
	const char* module_name,
	const char* var_name,
	PyObject** result)
{

	// 加载指定的模块
	PyObject* module = PyImport_ImportModule(module_name);
	if (!module || PyErr_Occurred()) {
		fprintf(stderr, "Can't load \"%s\"\n", module_name);
		PyErr_Clear();
		return -1;
	}

	// 获取模块中的变量
	PyObject* attr = PyObject_GetAttrString(module, var_name);
	Py_DECREF(module);

	if (!attr || PyErr_Occurred()) {
		PyErr_Clear();
		return -1;
	}

	// 转换结果为所需类型并写回 result
	int ret = PythonRuntime::convertResultNoGIL(attr, "O", result);
	return ret;
}
std::vector<uint8_t> PythonRuntime::openFile(const std::string& fullname)
{
	LOG(LOG_FILE, "[PythonRuntime] openFile - Opening: ", fullname);
	// 缓存：若本次打开的文件与上次相同，直接返回缓存内容
	if (!m_last_file.empty() && m_last_filename == fullname) {
		LOG(LOG_FILE, "[PythonRuntime] openFile - Returning cached file, size: ", m_last_file.size());
		return m_last_file;
	}

	// 在主文件系统中查找
	std::vector<uint8_t> file;

	// 文件路径以脚本路径开头时，去掉路径前缀
	const char* relative_path = fullname.c_str();
	if (fullname.find(m_script_path) == 0) {
		relative_path = fullname.c_str() + m_script_path.length();
	}

	// 从主文件系统中读取文件

	file = m_file_system.Open(relative_path);
	if (!file.empty()) {
		LOG(LOG_FILE, "[PythonRuntime] openFile - Found in main file system, size: ", file.size());
		// 更新缓存
		m_last_filename = fullname;
		m_last_file = file;
		return file;
	}


	// 主文件系统未命中：在模块文件系统映射中继续查找
	auto& mod_systems = mod_file_system_map;
	for (auto& pair : mod_systems) {
		const std::string& prefix = pair.first;
        // 用引用而非值拷贝整个 MCPFileSystem（含 FILE* 与整套 dir/file 表）：避免每次
        // import 触发深拷贝；懒加载的 m_file_table 修改直接作用于 map 内对象。
        MCPFileSystem& file_system = pair.second;

		// 文件路径以模块前缀开头时，去掉该前缀
		const char* mod_relative_path = fullname.c_str();
		if (fullname.find(prefix) == 0) {
			mod_relative_path = fullname.c_str() + prefix.length();
		}

		// 从模块文件系统中读取文件
		file = file_system.Open(mod_relative_path);
		if (!file.empty()) {
			// 更新缓存
			m_last_filename = fullname;
			m_last_file = file;
			return file;
		}
	}

	return std::vector<uint8_t>();  // 所有文件系统中均未找到
}
int PythonRuntime::convertResult(PyObject* py_res, const char* result_format, void* result)
{
	PyGILState_STATE oldstate = PyGILState_Ensure();

	// 检查 Python 对象是否有效
	if (!py_res || PyErr_Occurred()) {
		if (py_res) {
			Py_DECREF(py_res);
		}
		PyErr_Clear();
		PyGILState_Release(oldstate);
		return -4;  // Python 对象无效或存在异常
	}

	// 不需要存储结果时，直接释放对象并返回
	if (!result) {
		Py_DECREF(py_res);
		PyGILState_Release(oldstate);
		return 0;
	}

	// 将 Python 对象转换为 C++ 数据。
	// 返回值必须参与判定：只看 PyErr_Occurred() 会漏掉「解析失败但没挂异常」的情形
	// （原写法算了 parse_success 却从不读，/W4 直接报 C4189）。
	int parse_success = PyArg_Parse(py_res, result_format, result);

	if (!parse_success || PyErr_Occurred()) {
		// 转换过程中出现 Python 异常
		Py_DECREF(py_res);
		PyGILState_Release(oldstate);
		return -5;  // 转换失败
	}

	// 判断是否需要释放 Python 对象
	// 只有 "O" 格式不需要释放对象，因为对象的所有权被交给调用方
	if (result_format[0] != 'O' || result_format[1] != '\0') {
		// 非对象格式调用后需要释放 Python 对象
		Py_DECREF(py_res);
	}


	PyGILState_Release(oldstate);
	return 0;  // 成功
}
int PythonRuntime::convertResultNoGIL(PyObject* py_res, const char* result_format, void* result)
{

	// 检查 Python 对象是否有效
	if (!py_res || PyErr_Occurred()) {
		if (py_res) {
			Py_DECREF(py_res);
		}
		PyErr_Clear();
		return -4;  // Python 对象无效或存在异常
	}

	// 不需要存储结果时，直接释放对象并返回
	if (!result) {
		Py_DECREF(py_res);
		return 0;
	}

	// 将 Python 对象转换为 C++ 数据（同上：parse_success 必须参与判定）
	int parse_success = PyArg_Parse(py_res, result_format, result);

	if (!parse_success || PyErr_Occurred()) {
		// 转换过程中出现 Python 异常
		Py_DECREF(py_res);
		return -5;  // 转换失败
	}

	// 判断是否需要释放 Python 对象
	// 只有 "O" 格式不需要释放对象，因为对象的所有权被交给调用方
	if (result_format[0] != 'O' || result_format[1] != '\0') {
		// 非对象格式调用后需要释放 Python 对象
		Py_DECREF(py_res);
	}


	return 0;  // 成功
}
int PythonRuntime::runMethod(
	PyObject* object,
	const char* method_name,
	const char* result_format,
	void* result,
	const char* args_format,
	...)
{
	PyGILState_STATE oldstate = PyGILState_Ensure();

	// 获取方法对象
	PyObject* method = PyObject_GetAttrString(object, method_name);
	if (!method || PyErr_Occurred()) {
		fprintf(stderr, "Can't get method \"%s\"\n", method_name);
		PyErr_Clear();
		PyGILState_Release(oldstate);
		return -1;
	}

	// 构建参数
	va_list args;
	va_start(args, args_format);
	PyObject* py_args = Py_VaBuildValue(args_format, args);
	va_end(args);

	if (!py_args || PyErr_Occurred()) {
		Py_DECREF(method);
		PyErr_Clear();
		PyGILState_Release(oldstate);
		return -1;
	}

	// 调用方法
	PyObject* py_result = PyObject_CallObject(method, py_args);

	// 调用完成后释放参数与方法
	Py_DECREF(py_args);
	Py_DECREF(method);

	if (!py_result || PyErr_Occurred()) {
		if (py_result) {
			Py_DECREF(py_result);
		}
		PyErr_Clear();
		PyGILState_Release(oldstate);
		return -1;
	}

	// 转换结果
	int ret = PythonRuntime::convertResult(py_result, result_format, result);
	PyGILState_Release(oldstate);
	return ret;
}
int PythonRuntime::runMethodNoGIL(
	PyObject* object,
	const char* method_name,
	const char* result_format,
	void* result,
	const char* args_format,
	...)
{

	// 获取方法对象
	PyObject* method = PyObject_GetAttrString(object, method_name);
	if (!method || PyErr_Occurred()) {
		fprintf(stderr, "Can't get method \"%s\"\n", method_name);
		PyErr_Clear();
		return -1;
	}

	// 构建参数
	va_list args;
	va_start(args, args_format);
	PyObject* py_args = Py_VaBuildValue(args_format, args);
	va_end(args);

	if (!py_args || PyErr_Occurred()) {
		Py_DECREF(method);
		PyErr_Clear();
		return -1;
	}

	// 调用方法
	PyObject* py_result = PyObject_CallObject(method, py_args);

	// 调用完成后释放参数与方法
	Py_DECREF(py_args);
	Py_DECREF(method);

	if (!py_result || PyErr_Occurred()) {
		if (py_result) {
			Py_DECREF(py_result);
		}
		PyErr_Clear();
		return -1;
	}

	// 转换结果
	int ret = PythonRuntime::convertResultNoGIL(py_result, result_format, result);
	return ret;
}

// 加载 Python 真身启动器（init）。
//
// init 就必须在：start_game / on_rpc / reload / mod_reload 这些回退事件
// 明确的错误日志 —— 否则（例如 source 模式下缺 ./source/）启动只是**静默降级**：
static void LoadPythonLauncher() {
	if (!ImplSwitchLogic::PythonLauncherNeeded(Params::UseCpp(), Params::extra_callbacks)) {
		LOG(LOG_SCRIPTING, "[PythonRuntime] startUp - impl=cpp owns startup; 'import init' skipped");
		return;
	}
	LOG(LOG_SCRIPTING, "[PythonRuntime] startUp - Importing init module");
	if (PyRun_SimpleString("import init") != 0) {
		LOG(LOG_ERROR, "[PythonRuntime] startUp - 'import init' failed: Python-side startup "
			"(start_game / on_rpc / reload / mcp_compile) will not be registered");
	}
}

void PythonRuntime::startUp()
{
	LOG(LOG_SCRIPTING, "[PythonRuntime] startUp - Beginning Python initialization");
	// Windows 部署自带完整 stdlib + site-packages（python312/），必须屏蔽
	// 宿主环境变量与 site 机制，避免被机器上另一份 Python 干扰。
	// POSIX（含 Termux）用的是**系统 Python**：stdlib 与 site-packages 都在
	// 默认搜索路径里，此时屏蔽 site 会让 requests 等第三方库全部 import 失败，
	// 因此只在 Windows 上关闭。
#ifdef _WIN32
	Py_NoSiteFlag = 1;
	Py_IgnoreEnvironmentFlag = 1;
#endif
	char src[8];
	memset(src, '\0', sizeof(src));
	Logger::getInstance().log(LOG_INFO, "Python Initialize.");
	LOG(LOG_SCRIPTING, "[PythonRuntime] startUp - Calling Py_Initialize()");
	SetPythonHome();
	// 预检必须早于 Py_Initialize()：后者失败是 abort，不给我们说话的机会。
	if (!ProbeBundledPython()) {
		std::exit(2);
	}
	Py_Initialize();
	// Py3: the GIL is auto-initialized; release it so worker threads can acquire it.
	PyEval_SaveThread();
	PyGILState_STATE state = PyGILState_Ensure();
	LOG(LOG_SCRIPTING, "[PythonRuntime] startUp - Initializing built-in modules");
	initModules();

	PyRun_SimpleStringFlags("import sys", nullptr);
	LOG(LOG_SCRIPTING, "[PythonRuntime] startUp - sys module imported");

	// Python 侧的崩溃现场：faulthandler 在 SIGSEGV/SIGABRT 等致命信号时
	// 把**所有线程**的 Python 栈写进 python_crash.log。C++ 的 CrashGuard 只能
	// 看到 C++ 栈；插件里崩在 C 扩展/CPython 内部时，没有这份栈几乎无法定位。
	// 同时接管 sys/threading 的 excepthook：插件线程里没被捕获的异常过去只会
	// 打印到已经被 UI 接管的 stdout（进程退出后什么都看不到），现在一并落盘。
	PyRun_SimpleStringFlags(
		"try:\n"
		"    import faulthandler\n"
		"    import sys, threading, traceback, time\n"
		"    _pc_log = open('python_crash.log', 'a', encoding='utf-8')\n"
		"    faulthandler.enable(_pc_log, all_threads=True)\n"
		"    def _pc_write(title, exc_type, exc_value, exc_tb):\n"
		"        try:\n"
		"            _pc_log.write('\\n===== %s %s =====\\n' % (title, time.strftime('%Y-%m-%d %H:%M:%S')))\n"
		"            traceback.print_exception(exc_type, exc_value, exc_tb, file=_pc_log)\n"
		"            _pc_log.flush()\n"
		"        except Exception:\n"
		"            pass\n"
		"    def _pc_sys_hook(exc_type, exc_value, exc_tb):\n"
		"        _pc_write('uncaught python exception', exc_type, exc_value, exc_tb)\n"
		"        sys.__excepthook__(exc_type, exc_value, exc_tb)\n"
		"        try:\n"
		"            sys.stderr.flush()\n"
		"        except Exception:\n"
		"            pass\n"
		"    def _pc_thread_hook(args):\n"
		"        _pc_write('uncaught thread exception (%s)' % getattr(args.thread, 'name', '?'),\n"
		"                  args.exc_type, args.exc_value, args.exc_traceback)\n"
		"    sys.excepthook = _pc_sys_hook\n"
		"    threading.excepthook = _pc_thread_hook\n"
		"except Exception:\n"
		"    pass\n",
		nullptr);

	// stdout 可能已被重定向到管道（VectorUI 会把输出捕获进日志面板）。
	// 当 stdout 不是控制台时，Python 会按 ANSI 代码页编码并做块缓冲，
	// 插件 print() 的中文会被攒在 4-8KB 的块里、且编码不对而显示为乱码。
	// 这里强制改成行缓冲 + UTF-8，让插件日志能即时且正确地进入面板。
	PyRun_SimpleStringFlags(
		"try:\n"
		"    for _s in (sys.stdout, sys.stderr):\n"
		"        if _s is not None:\n"
		"            _s.reconfigure(encoding='utf-8', line_buffering=True, errors='replace')\n"
		"except Exception:\n"
		"    pass\n",
		nullptr);

	if (ConfigLoader::use_mcp) {
		LOG(LOG_SCRIPTING, "[PythonRuntime] startUp - Using MCP file system mode");
		if (Params::logger) {
			puts((string("[python] Use mcp at \"") + VANILLA_MCP + '\"').data());
			puts((string("[python] Use mcp init at \"") + VANILLA_MCP + '\"').data());
		}
		if (Params::logger) {
			PyRun_SimpleStringFlags("print('Python', sys.version_info)", nullptr);
			PyRun_SimpleStringFlags("print(sys.path)", nullptr);
		}


		// 设置脚本路径
		std::string script_path = "vanilla.mcp";
		m_script_path = script_path;

		// 获取 sys.path 列表
		PyObject* sys_path = nullptr;
		PythonRuntime::getGlobal("sys", "path", &sys_path);
		if (Params::logger)
			PyRun_SimpleStringFlags("print(sys.path)", nullptr);

		if (sys_path && PyList_Check(sys_path)) {
			// S55：原实现清空整条 sys.path（含解释器自带的 stdlib/site-packages），
			// 只靠下面逐个 append 重建；任何一处遗漏（平台差异、后续改动）都会让
			// 标准库 import 直接失败，而 source 模式并不清空 —— 两种模式行为不一致。
			// 改为只摘除上次启动遗留的 MCP 脚本根（"vanilla.mcp" 及其子目录），
			// 其余条目（stdlib / site-packages / 用户路径）原样保留。
			// 目录项重复 append 无害（import 取首个命中），故不必去重。
			const std::string mcp_root = m_script_path;   // "vanilla.mcp"
			for (Py_ssize_t i = PyList_Size(sys_path) - 1; i >= 0; --i) {
				PyObject* item = PyList_GetItem(sys_path, i);   // 借用引用
				if (!item || !PyUnicode_Check(item)) continue;
				const char* s = PyUnicode_AsUTF8(item);
				if (!s) { PyErr_Clear(); continue; }
				if (std::strncmp(s, mcp_root.c_str(), mcp_root.size()) == 0) {
					PySequence_DelItem(sys_path, i);
				}
			}

			// 添加各个模块路径
			PythonRuntime::runMethod(sys_path, "append", src, 0, "(s)", (void*)m_script_path.c_str());

			std::string minecraft_path = m_script_path + "minecraft/";
			PythonRuntime::runMethod(sys_path, "append", src, 0, "(s)", (void*)minecraft_path.c_str());

			std::string framework_path = m_script_path + "framework/";
			PythonRuntime::runMethod(sys_path, "append", src, 0, "(s)", (void*)framework_path.c_str());

			std::string lib_path = m_script_path + "lib/";
			PythonRuntime::runMethod(sys_path, "append", src, 0, "(s)", (void*)lib_path.c_str());

			std::string lobby_path = m_script_path + "lobby/";
			PythonRuntime::runMethod(sys_path, "append", src, 0, "(s)", (void*)lobby_path.c_str());

			std::string mod_path = m_script_path + "mod/";
			PythonRuntime::runMethod(sys_path, "append", src, 0, "(s)", (void*)mod_path.c_str());

			std::string sunshine_path = m_script_path + "sunshine/";
			PythonRuntime::runMethod(sys_path, "append", src, 0, "(s)", (void*)sunshine_path.c_str());

			// 插件目录：默认 ./scripts；若 VQ 通过 --PluginDir 秘密指定了藏匿路径，则使用该路径
			std::string scripts_path = Params::plugin_dir.empty() ? "./scripts" : Params::plugin_dir;
			// 同步给 Python 层（init.py 通过环境变量 VECTOR_PLUGIN_DIR 读取同一路径）
#ifdef _WIN32
			_putenv_s("VECTOR_PLUGIN_DIR", scripts_path.c_str());
#else
			setenv("VECTOR_PLUGIN_DIR", scripts_path.c_str(), 1);
#endif
			PythonRuntime::runMethod(sys_path, "append", src, 0, "(s)", (void*)scripts_path.c_str());
		}
		if (Params::logger)
			PyRun_SimpleStringFlags("print(sys.path)", nullptr);
		LOG(LOG_FILE, "[PythonRuntime] startUp - Loading MCP file: ", VANILLA_MCP);
		MCPFileSystem PublicMCP(VANILLA_MCP);
		//PythonRuntime::McpList.push_back(PublicMCP);
		m_file_system = PublicMCP;
		LOG(LOG_FILE, "[PythonRuntime] startUp - Opening redirect.mcs");
		std::vector<uint8_t> file = PublicMCP.Open("redirect.mcs");
		if (file.size()) {
			LOG(LOG_SCRIPTING, "[PythonRuntime] startUp - redirect.mcs loaded, size: ", file.size());
			// 异或解密头 4 字节。原写法 `*(int*)file.data() ^= ...` 有两个问题：
			//   1) 只判断了 size() != 0，却按 4 字节读写 —— 长度 1..3 时是堆越界写；
			//   2) 以 int* 访问 uint8_t 缓冲区违反严格别名与对齐要求（UB）。
			// 改为 memcpy 往返，长度不足 4 时原样跳过（文件异常，交给下面的解析失败路径）。
			if (file.size() >= 4) {
				uint32_t head = 0;
				memcpy(&head, file.data(), 4);
				head ^= 1966019809u;
				memcpy(file.data(), &head, 4);
			}
			ZlibCompress zlibl;
			file = zlibl.MCPDecompress(file);
			if (file.size() < 8) {
				LOG(LOG_ERROR, "[PythonRuntime] startUp - redirect.mcs decompress failed or too short, size: ", file.size());
				PyGILState_Release(state);
				return;
			}
			LOG(LOG_SCRIPTING, "[PythonRuntime] startUp - Decompressed size: ", file.size());
			PyCodeObject* code_t = PythonUtils::ReadMarshalCodeObject((char*)file.data(), (int)file.size());
			// ReadMarshalCodeObject 失败时返回 NULL 并设置 Python 异常。
			// 直接把它交给 PyImport_ExecCodeModuleEx 会在内部对 NULL 取属性 -> 崩溃。
			if (!code_t) {
				LOG(LOG_ERROR, "[PythonRuntime] startUp - redirect.mcs is not a valid marshal code object");
				PyErr_Print();
				PyGILState_Release(state);
				return;
			}
			LOG(LOG_SCRIPTING, "[PythonRuntime] startUp - Executing redirect module");
			PyImport_ExecCodeModuleEx((char*)"redirect", (PyObject*)code_t, (char*)"");
			Py_DECREF(code_t);
			LoadPythonLauncher();
			//PyImport_ImportModule("init");
		}
		else
		{
			LOG(LOG_ERROR, "[PythonRuntime] startUp - redirect.mcs not found!");
			Logger::getInstance().log(LOG_ERROR, "The file does not exist.");
		}
	}
	else
	{
		LOG(LOG_SCRIPTING, "[PythonRuntime] startUp - Using Python source mode");
		if (Params::logger) {
			puts("[python] Use python source at \"source\"");
			PyRun_SimpleStringFlags("print('Python', sys.version_info)", nullptr);
			PyRun_SimpleStringFlags("print(sys.path)", nullptr);
		}
		// 设置脚本路径
		std::string script_path = "./source";
		m_script_path = script_path;

		// 获取 sys.path 列表
		PyObject* sys_path = nullptr;
		PythonRuntime::getGlobal("sys", "path", &sys_path);
		if (Params::logger)
			PyRun_SimpleStringFlags("print(sys.path)", nullptr);

		if (sys_path && PyList_Check(sys_path)) {
			// NOTE: do NOT clear sys.path here in Py3 - it would erase the
			// stdlib search paths and break every standard-library import.
			// Just append our framework/plugin paths below.

			// 添加各个模块路径
			PythonRuntime::runMethod(sys_path, "append", src, 0, "(s)", (void*)m_script_path.c_str());

			// 插件目录：默认 ./scripts；若 VQ 通过 --PluginDir 秘密指定了藏匿路径，则使用该路径
			std::string scripts_path = Params::plugin_dir.empty() ? "./scripts" : Params::plugin_dir;
			// 同步给 Python 层（init.py 通过环境变量 VECTOR_PLUGIN_DIR 读取同一路径）
#ifdef _WIN32
			_putenv_s("VECTOR_PLUGIN_DIR", scripts_path.c_str());
#else
			setenv("VECTOR_PLUGIN_DIR", scripts_path.c_str(), 1);
#endif
			PythonRuntime::runMethod(sys_path, "append", src, 0, "(s)", (void*)scripts_path.c_str());

			// NOTE: tooldelta_framework/ 是 m_script_path 下的包（已 append）。
			// 不要再 append m_script_path + /tooldelta：把包目录加进 sys.path 会使其子模块
			// 提升为顶层名字，可能产生第二个不相连的 event_cbs 注册表。

			// site-packages so third-party libraries (requests, etc.) are importable.
			// Windows 部署自带 python312/Lib/site-packages；POSIX（含 Termux）
			// 用的是系统 Python，其 site-packages 已在默认 sys.path 里，
			// 硬塞 "./python312/..." 只会加进一个不存在的目录。
#ifdef _WIN32
			std::string site_path = "./python312/Lib/site-packages";
			PythonRuntime::runMethod(sys_path, "append", src, 0, "(s)", (void*)site_path.c_str());
#endif
		}
		if (Params::logger)
			PyRun_SimpleStringFlags("print(sys.path)", nullptr);
		//PyRun_SimpleString((StringSplitUtils::escape_backslashes("sys.path.append('./source')")).data());
		InstallPluginCompat();
		LoadPythonLauncher();
		//PyImport_ImportModule("init");
	}

	PyGILState_Release(state);
	//PyThreadState* main_state = PyEval_SaveThread();
}

void PythonRuntime::initModules()
{
    // Python 3: each PyInit_X() creates the module; RegisterModule puts it
    // into sys.modules so `import name` works. socket/select/ctypes are no
    // longer registered here - Python 3.12 provides them from its stdlib.
    LOG(LOG_SCRIPTING, "[PythonRuntime] initModules - Initializing api_errors module");
    RegisterModule(PyInit_api_errors(), "api_errors");
    LOG(LOG_SCRIPTING, "[PythonRuntime] initModules - Initializing nbt module");
    RegisterModule(PyInit_nbt(), "nbt");
    LOG(LOG_SCRIPTING, "[PythonRuntime] initModules - Initializing packets module");
    RegisterModule(PyInit_packets(), "packets");
    LOG(LOG_SCRIPTING, "[PythonRuntime] initModules - Initializing game_state module");
    RegisterModule(PyInit_game_state(), "game_state");
    LOG(LOG_SCRIPTING, "[PythonRuntime] initModules - Initializing client_instance module");
    RegisterModule(PyInit_client_instance(), "client_instance");
    LOG(LOG_SCRIPTING, "[PythonRuntime] initModules - Initializing easy_utils module");
    RegisterModule(PyInit_easy_utils(), "easy_utils");
    LOG(LOG_SCRIPTING, "[PythonRuntime] initModules - Initializing _client module");
    RegisterModule(PyInit__client(), "_client");
    LOG(LOG_SCRIPTING, "[PythonRuntime] initModules - Initializing tan_game module");
    register_tan_lobby_game_module();
	LOG(LOG_SCRIPTING, "[PythonRuntime] initModules - Initializing websocket module");
	RegisterModule(PyInit__websocket(), "_websocket");
	LOG(LOG_SCRIPTING, "[PythonRuntime] initModules - Initializing aes module");
	RegisterModule(PyInit_aes(), "aes");
	LOG(LOG_SCRIPTING, "[PythonRuntime] initModules - Initializing chacha module");
	RegisterModule(PyInit__chacha(), "_chacha");
	LOG(LOG_SCRIPTING, "[PythonRuntime] initModules - Initializing raknet module");
	RegisterModule(PyInit__raknet(), "_raknet");
	LOG(LOG_SCRIPTING, "[PythonRuntime] initModules - Initializing utility module");
	RegisterModule(PyInit_utility(), "utility");
	LOG(LOG_SCRIPTING, "[PythonRuntime] initModules - Initializing setting module");
	RegisterModule(PyInit_setting(), "setting");
	LOG(LOG_SCRIPTING, "[PythonRuntime] initModules - Initializing mod_log module");
	RegisterModule(PyInit_mod_log(), "mod_log");
	LOG(LOG_SCRIPTING, "[PythonRuntime] initModules - Initializing engine module");
	RegisterModule(PyInit_engine(), "engine");
	LOG(LOG_SCRIPTING, "[PythonRuntime] initModules - Initializing rotor module");
	RegisterModule(PyInit_rotor(), "rotor");
	LOG(LOG_SCRIPTING, "[PythonRuntime] initModules - Initializing fop module");
	RegisterModule(PyInit_fop(), "fop");
	LOG(LOG_SCRIPTING, "[PythonRuntime] initModules - Initializing pkt module");
	RegisterModule(PyInit_pkt(), "pkt");
	LOG(LOG_SCRIPTING, "[PythonRuntime] initModules - Initializing neolib module");
	RegisterModule(PyInit_neolib(), "neolib");
	LOG(LOG_SCRIPTING, "[PythonRuntime] initModules - Initializing tooldelta module");
	RegisterModule(PyInit_tooldelta(), "tooldelta");
	LOG(LOG_SCRIPTING, "[PythonRuntime] initModules - Initializing prism module");
	RegisterModule(PyInit_prism(), "prism");
	LOG(LOG_SCRIPTING, "[PythonRuntime] initModules - Initializing tools module");
	RegisterModule(PyInit_tools(), "tools");
	LOG(LOG_SCRIPTING, "[PythonRuntime] initModules - All modules initialized");
}
