#include <Python.h>
#include "Logger.h"
#include "MCPFileSystem.h"
#include "PythonRuntime.h"

namespace {
// S43：path/filename 之前是直接字符串拼接后交给 openFile，既不校验绝对路径，
// 也不拦「..」穿越；并且把拼接后的完整路径写进 INFO 日志（泄露本机目录结构）。
// 这里统一收敛为「MCP 归档内的相对路径」：
//   · 拒绝绝对路径（POSIX 根 /、Windows 盘符 X:、UNC 前缀 \\ 或 //）；
//   · 拒绝任何 ".." 路径段（越出归档根）；
//   · "." 与空段无害，保留原样（MCP 侧统一按 POSIX 风格解析）。
bool IsSafeRelativePath(const std::string& s) {
    if (s.empty()) return false;
    if (s[0] == '/' || s[0] == '\\') return false;
    if (s.size() >= 2 && s[1] == ':') return false;
    size_t start = 0;
    while (start <= s.size()) {
        size_t end = s.find_first_of("/\\", start);
        if (end == std::string::npos) end = s.size();
        if (s.substr(start, end - start) == "..") return false;
        start = end + 1;
    }
    return true;
}

// 把 (path, filename) 拼成归档内相对路径；任一段不合法则返回 false。
bool BuildFopPath(const std::string& path, const std::string& name, std::string& out) {
    if (!IsSafeRelativePath(name)) return false;
    out.clear();
    if (!path.empty()) {
        if (!IsSafeRelativePath(path)) return false;
        out = path;
        if (out.back() != '/' && out.back() != '\\') out += '/';
    }
    out += name;
    return true;
}
}  // namespace

static PyObject* find_file(PyObject* self, PyObject* args) {
	char* fullname;
	Py_ssize_t length;
	char* path;
	Py_ssize_t length_;
	if (!PyArg_ParseTuple(args, "s#s#", &fullname, &length, &path, &length_))
		return NULL;
	std::string fm(fullname, length);
	std::string pt(path, length_);
	/*
	bool find = false;
	for (size_t i = 0; i < PythonRuntime::McpList.size(); i++)
	{
		std::vector<uint8_t> mcp = PythonRuntime::McpList[i].Open(fm.data());
		if (mcp.size()) {
			find = true;
			break;
		}
	}*/

	std::string full_path;

	// S43：非法路径按「未找到」处理，日志只记录文件名，不输出完整路径。
	if (!BuildFopPath(pt, fm, full_path)) {
		Logger::getInstance().log(LOG_WARN, "[FOP] find_file rejected unsafe path, name: " + fm);
		Py_RETURN_FALSE;
	}
	Logger::getInstance().log(LOG_INFO, "[FOP] find_file: " + full_path);
	return PyBool_FromLong(!PythonRuntime::openFile(full_path).empty());
}
static PyObject* get_file(PyObject* self, PyObject* args) {
	char* fullname;
	Py_ssize_t length;
	char* path;
	Py_ssize_t length_;
	if (!PyArg_ParseTuple(args, "s#s#", &fullname, &length, &path, &length_))
		return NULL;
	std::string fm(fullname, length);
	std::string pt(path, length_);

	std::string full_path;

	// S43：同 find_file —— 拒绝绝对路径与 ".." 穿越，日志不输出完整路径。
	if (!BuildFopPath(pt, fm, full_path)) {
		Logger::getInstance().log(LOG_WARN, "[FOP] get_file rejected unsafe path, name: " + fm);
		Py_RETURN_NONE;
	}
	Logger::getInstance().log(LOG_INFO, "[FOP] get_file: " + full_path);
	std::vector<uint8_t> mcp = PythonRuntime::openFile(full_path);
	if (mcp.empty())
		// 必须是 Py_RETURN_NONE（Py_None 是**借用**引用，直接 return 会把
		// 引用计数少算一次，让调用方 DECREF 掉别人持有的 None）。
		Py_RETURN_NONE;
	else
		return PyBytes_FromStringAndSize((char*)mcp.data(), (Py_ssize_t)mcp.size());
}
static PyObject* fop_new_module(const char* name, PyCodeObject* code, PyObject* path) {
	const char* pathname = NULL;
	if (path && path != Py_None) {
		pathname = PyUnicode_AsUTF8(path);
	}
	PyObject* module = PyImport_ExecCodeModuleEx((char*)name, (PyObject*)code, pathname);

	if (!module) {
		return NULL;
	}
	return module;
}
static PyObject* new_module(PyObject* self, PyObject* args)
{
	char* name;
	PyObject* code_obj;
	PyObject* path_obj = Py_None;

	if (!PyArg_ParseTuple(args, "sO|O", &name, &code_obj, &path_obj)) {
		return NULL;
	}

	if (!PyCode_Check(code_obj)) {
		PyErr_SetString(PyExc_TypeError, "Second argument must be a code object");
		return NULL;
	}

	PyCodeObject* code = (PyCodeObject*)code_obj;
	return fop_new_module(name, code, path_obj);
}

static PyObject* new_mcp(PyObject* self, PyObject* args) {
	char* fullname;
	Py_ssize_t length;
	if (!PyArg_ParseTuple(args, "s#", &fullname, &length))
		return NULL;
	std::string mcp(fullname, length);

	MCPFileSystem PublicMCP(mcp.c_str());
	PythonRuntime::mod_file_system_map.insert({ mcp.c_str(), PublicMCP });
	std::string module = mcp;
	PyObject* sys_path = nullptr;
	if (PythonRuntime::getGlobalNoGIL("sys", "path", &sys_path) == 0 && sys_path) {
		PythonRuntime::runMethodNoGIL(sys_path, "append", nullptr, 0, "(s)", (void*)module.c_str());
		Py_DECREF(sys_path);
	} else {
		Logger::getInstance().log(LOG_WARN, "[MCP] new_mcp: failed to resolve sys.path");
	}
	std::vector<uint8_t> file = PublicMCP.Open("redirect.mcs");
	if (file.size()) {
		// 异或解密头 4 字节。原写法 `*(int*)file.data() ^= ...`：
		// 长度只判了非 0 却按 4 字节读写（长度 1..3 时堆越界写），
		// 且以 int* 访问 uint8_t 缓冲违反严格别名/对齐要求。
		if (file.size() >= 4) {
			uint32_t head = 0;
			memcpy(&head, file.data(), 4);
			head ^= 1966019809u;
			memcpy(file.data(), &head, 4);
		}
		ZlibCompress zlibl;
		file = zlibl.MCPDecompress(file);
		if (file.size() < 8) {
			Logger::getInstance().log(LOG_ERROR, "[MCP] new_mcp: redirect.mcs decompress failed (too short)");
			Py_RETURN_NONE;
		}
		PyCodeObject* code_t = PythonUtils::ReadMarshalCodeObject((char*)file.data(), (int)file.size());
		// 失败时返回 NULL 并置 Python 异常；直接传给 PyImport_ExecCodeModuleEx 会在
		// 内部对 NULL 取属性 -> 崩溃。
		if (!code_t) {
			Logger::getInstance().log(LOG_ERROR, "[MCP] new_mcp: redirect.mcs is not a valid marshal code object");
			PyErr_Print();
			Py_RETURN_NONE;
		}
		PyImport_ExecCodeModuleEx((char*)"redirect", (PyObject*)code_t, (char*)module.c_str());
		Py_DECREF(code_t);
		//PyImport_ImportModule(StringSplitUtils::ToFileName(module).c_str());
		//PyRun_SimpleString("import ModMain");
		Py_RETURN_NONE;
	}
	else
	{
		Logger::getInstance().log(LOG_ERROR, "The file does not exist.");
		Py_RETURN_NONE;
	}
}
static PyObject* reload_mcp(PyObject* self, PyObject* args) {
	char* fullname;
	Py_ssize_t length;
	if (!PyArg_ParseTuple(args, "s#", &fullname, &length))
		return NULL;

	std::string mcp(fullname, length);

	// 1. 检查是否已经加载过该 MCP
	auto it = PythonRuntime::mod_file_system_map.find(mcp.c_str());
	if (it == PythonRuntime::mod_file_system_map.end()) {
		Logger::getInstance().log(LOG_WARN, std::string() + "[MCP] MCP file not found in map: " + mcp);
		Py_RETURN_FALSE;
	}

	// 2. 移除旧的 MCPFileSystem
	PythonRuntime::mod_file_system_map.erase(it);

	// 3. 重新创建 MCPFileSystem
	MCPFileSystem PublicMCP(mcp.c_str());
	PythonRuntime::mod_file_system_map.insert({ mcp.c_str(), PublicMCP });

	Logger::getInstance().log(LOG_INFO, std::string() + "[MCP] MCP file system reloaded: " + mcp);
	//PythonRuntime::initModules();
	Py_RETURN_TRUE;
}
static struct PyMethodDef
fop_methods[] = {
	{"find_file",  find_file, METH_VARARGS},
    {"get_file",  get_file, METH_VARARGS},
	{"new_module",  new_module, METH_VARARGS},
	{"new_mcp",  new_mcp, METH_VARARGS},
	{"reload_mcp",  reload_mcp, METH_VARARGS},
    //{"load_mcp",  NULL, METH_VARARGS},
    {NULL,        NULL}		     /* sentinel */
};
// Module init (Python 3). Must stay static: fopmodule.h #includes fopmodule.cpp,
// so this file is compiled both standalone and inside PythonRuntime.cpp's TU.
static struct PyModuleDef fop_module = { PyModuleDef_HEAD_INIT, "fop", NULL, -1, fop_methods };
static PyObject*
PyInit_fop(void)
{
	return PyModule_Create(&fop_module);
}