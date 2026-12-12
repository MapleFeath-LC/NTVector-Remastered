// application.cpp : 此文件包含 main 函数。
// Py_ENABLE_SHARED 由工程属性与 pyconfig.h 提供，此处不再重复 #define（C4005）。
//#define Linker_NtUniSdk

//#define Linker_EnvSdk
//#define Linker_NtUniSdk
//#define ZLIB_WINAPI
#include <Python.h>
#ifdef _WIN32
// 必须先于 <windows.h>（本文件后面才包含）：后者会带入 legacy <winsock.h>，
// 与 SLikeNet / libdatachannel 使用的 <winsock2.h> 直接冲突
//（sockaddr/sockaddr_in 重定义，随后 ws2tcpip.h 整段解析失败）。
// 删掉 Network/RakNetClient.h（S98，它曾顺带把 winsock2.h 带进本 TU）之后，
// 这层隐含的顺序依赖没有了载体，必须在这里显式补回。
#include <winsock2.h>
#include <ws2tcpip.h>
#endif
#include <iostream>
#include <cstdio>
#include <string>
#include <chrono>
#include <thread>
#include <stdlib.h>
#include <cassert>
#include <cerrno>
#include <exception>
#include <typeinfo>
#include "StartupParams.h"
#include "FileUtils.h"
#include "Base64Cpp.h"
#include "ECDSA.h"
#include "ECC.h"
#include "AES_GCM.h"
#include "Logger.h"
#include "ConfigLoader.h"
#include "ConnectInstance.h"
#include "Network/TanLobby.h"
#include "Network/TanHost.h"
#include "PacketBase.h"
#include "PacketCommon.h"
#include "MCPHash.h"
#include "SkinConverter.h"
#include "PythonUtils.h"
#include "CallbackManager.h"
#include "MCPFileSystem.h"
#include "PythonRuntime.h"
#include "StringSplitUtils.h"
#include "Python/EventWorkerPool.h"
#include "Python/TimeoutWatchService.h"
#include "LoginAuth.h"
// 直接写真实路径：根目录的 *.h 只是历史转发 shim，新文件不再往里加。
#include "Core/OnlineReport.h"
#include "WebSocketVirtualWrapper.h"
#include "rtc/rtc.hpp"
#include "ClientInstance.h"
#include "HostMain.h"
#include "CrashGuard.h"
#include "ImplSwitch.h"
#include "LogLevelLogic.h"
#include "MPayWrapper.h"
#include "MinecraftClientDataUtils.h"
#include "VectorUI.h"
#include "VectorConsole.h"
#include "platform/PlatformThread.h"   // 跨平台线程/进程优先级 + 定时器分辨率
//#include "NewLogger.h"
/*
   Json::FastWriter write;
   Json::Value root;
   root["content"] = "Hello JsonCpp";
   std::cout << write.write(root);
   */
   //CreateClient("115.236.125.93", 17084);
   //std::cin.get();
   //Disconnection();

#ifdef Linker_NtUniSdk
#include "NtUniSdkBase.h"
#include "MPayDelegate.h"

NtUniSDK::INtUniSdkGamerInterface* ctx;
#endif // !Linker_NtUniSdk

#ifdef _WIN32
#include <windows.h>
#include <mmsystem.h>
#include <io.h>
#include <fcntl.h>
#pragma comment(lib, "winmm.lib")
#endif

#define VANILLA_MCP "vanilla.mcp"
unsigned int MinecraftBedrockProtocolVersion = 860;
// 登录链里的 GameVersion 必须与协议号匹配（上游按版本注入，本工程同样变量化）。
// 默认与 860/1.21.120 对应；--protocol 切换时由 GameVersionForProtocol() 同步更新。
std::string MinecraftBedrockGameVersion = "1.21.120";
ClientInstance* g_client_instance;
//ConnectInstance* RakNet_connect;
//assert(false, "error error error error");
bool use_mcp = true;

// 协议号 -> GameVersion 映射：只登记本工程验证过的组合。
// 未知协议保持当前值（调用方可能已显式设置），避免把 GameVersion 误降/误升。
static std::string GameVersionForProtocol(unsigned int protocol) {
    switch (protocol) {
        case 860: return "1.21.120";
        case 898: return "1.21.130";
        default:  return MinecraftBedrockGameVersion;
    }
}

#ifdef _WIN32
bool enableVTMode() {
	HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
	if (hOut == INVALID_HANDLE_VALUE) return false;

	DWORD dwMode = 0;
	if (!GetConsoleMode(hOut, &dwMode)) return false;

	dwMode |= ENABLE_VIRTUAL_TERMINAL_PROCESSING;
	return SetConsoleMode(hOut, dwMode);
}
#else
bool enableVTMode() { return true; }
#endif

// Blocks the main thread for the lifetime of the process. The real work runs on
// the engine's own threads (connection receive loop, event worker pool, Python
// interpreter), so main only needs to stay alive after handing off.
//
// S30：工作线程不再直接 exit()，而是置 Params::exitRequested（见 StartupParams.h）。
// 这里轮询该标志，在主线程这个安全点上执行 std::exit —— atexit 链（VectorUI::Stop
// 等）由主线程跑，不会与仍持锁/持 GIL 的工作线程并发。
[[noreturn]] void WaitForever() {
    while (!Params::exitRequested.load(std::memory_order_acquire)) {
        // 外部退出请求：启动器写 client.quit。
        // 先让游戏连接优雅离服（发 Disconnect(5) 并等待发送缓冲刷完），再请求进程退出。
        if (FILE* f = std::fopen("client.quit", "rb")) {
            std::fclose(f);
            std::remove("client.quit");
            LOG(LOG_INFO, "[Main] client.quit detected; quitting game gracefully");
            if (ClientInstance::Lease lease = g_client_acquire()) {
                lease->quitGame("正在退出游戏", 800);
            }
            Params::RequestExit(0);
            continue;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    std::exit(Params::exitCode.load(std::memory_order_relaxed));
}

// --netcheck[=秒]：网络链路检查（本客户端 <-> 当前所连的游戏服务端）
//
// 违规并断线，所以「主动灌流量测带宽」这条路在本协议上根本走不通，上行/下行速率
// ⚠ 这里**不接管进程、不早退**：链路数据要等连接建立后才有意义。旧版
// （完整说明见 _comment_backup 同名文件）
static bool ApplyNetCheckOption(int argc, char** argv) {
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a != "--netcheck" && a.rfind("--netcheck=", 0) != 0) {
            continue;
        }

        // 区间判定必须在 long 上做、最后一步才窄化：先 static_cast<int> 再判区间，
        // --netcheck=4294967297 会被截成 1（回绕），正好落进合法区间 —— 于是「超大间隔」
        // 静默变成「每秒一条」，把接收线程刷满日志。同理 strtol 溢出要按 ERANGE 挡掉。
        long intervalSec = 10;   // 默认每 10 秒一条
        if (a.rfind("--netcheck=", 0) == 0) {
            const char* value = a.c_str() + 11;
            // 必须先验纯数字再取值：strtol 对 "abc" 返回 0 且 endptr 不动，
            // 直接取用会把 --netcheck=abc 静默当成 0（= 关闭）继续跑。
            char* end = nullptr;
            errno = 0;
            const long parsed = strtol(value, &end, 10);
            if (end == value || *end != '\0' || errno == ERANGE) {
                std::cout << "[netcheck] 间隔取值非法: " << value << "\n";
                return false;
            }
            intervalSec = parsed;
        }

        // 夹紧：小于 1 秒会变成几乎每包一条日志（刷屏并拖慢接收线程），
        // 过大则形同关闭。
        if (intervalSec < 1 || intervalSec > 3600) {
            std::cout << "[netcheck] 间隔需在 [1, 3600] 秒内\n";
            return false;
        }

        Params::netCheckIntervalSec = static_cast<int>(intervalSec);
        std::cout << "[netcheck] 已开启：连上服务端后每 " << intervalSec
                  << " 秒输出一条链路报告（延迟 / 丢包 / 上下行速率 / 积压）\n";
    }
    return true;
}

// 日志回调函数
void LogHookCallback(const char* message) {
	if (Params::logger)
		// 用 '\n' 而不是 std::endl：后者每行强制 flush 一次（每行一次 write 系统调用），
		// 高频日志下这部分开销完全落在接收线程上。cout 本身仍会立即写出，行为不变。
		std::cout << message << '\n';
}

// --crash-log[=<路径>] / --no-crash-guard：崩溃捕获的落盘位置与总开关。
//
// ⚠ 必须**独立于下面的完整参数解析**、且在 main 的第一件事就要拿到：
//   初始化期的崩溃（缺 DLL、Python 解释器建不起来之后解引用空指针）同样要抓住，
//   那种崩法发生时下面的解析循环根本还没跑到。
struct CrashOptions {
    bool        enabled = true;
    bool        dump = true;      // --no-crash-dump：只关 minidump，文本 crash.log 照写
    std::string logPath;      // 空 = CrashGuard 默认（./crash.log）
};

static CrashOptions ApplyCrashOptions(int argc, char** argv) {
    CrashOptions opt;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--no-crash-guard") {
            opt.enabled = false;
            continue;
        }
        if (a == "--no-crash-dump") {
            opt.dump = false;
            continue;
        }
        if (a == "--crash-log") {
            if (i + 1 < argc) opt.logPath = argv[i + 1];
            continue;
        }
        if (a.rfind("--crash-log=", 0) == 0) {
            opt.logPath = a.substr(12);
        }
    }
    return opt;
}

// --impl=cpp|python：实现通道（唯一权威是 Params::impl，见 StartupParams.h）。
//
//   cpp（默认）—— C++ 原生接管启动编排 / 插件生命周期 / 宿主 --do_main；
//   python      —— 上述全部交回 Python 真身路径（连额外回调注册一起退）。
//
// 取值非法时告警并**保留默认 cpp**（与 --ServerPort / --protocol 一致：
// 一个笔误不该让整个进程起不来，但要把「没生效」这件事说出来）。
static void ApplyImplOption(const std::string& value) {
    bool useCpp = true;
    if (!ImplSwitchLogic::ParseUseCpp(value, useCpp)) {
        std::cout << "[impl] 取值非法: '" << value << "'（应为 cpp 或 python），保留默认 cpp\n";
        return;
    }
    Params::impl = useCpp ? Params::ImplMode::Cpp : Params::ImplMode::Python;
    std::cout << (useCpp
                  ? "[impl] C++ 原生实现（默认）\n"
                  : "[impl] Python 实现（C++ 接管点全部交回 Python 真身）\n");
}

static int VectorMain(int argc, char* argv[]);

//
//   不带值 / =all  -> 全部（**默认**；与「加等级之前」的输出逐字节一致）
//   =error        -> 只放行错误类别（LOG_ERROR 位）
//
// 取值非法时**仍然打开日志**：参数名 `--logger=...` 已经把「要开日志」这个意图
// 表达得很明确，值拼错只该把等级降级为默认 all，不该连日志一起关掉。
// 等级规则本身在 Core/LogLevelLogic.h（纯逻辑、可独立编译进对照实验）；
// 这里只负责把结果写回 Params（唯二写点：本函数 + StartupParams.cpp 的默认值），
// 再由解析收口统一灌进 Logger（见下方的 setLevel 调用）。
static void ApplyLoggerOption(const std::string& value) {
    Params::logger = true;
    LogLevelLogic::Level lv = LogLevelLogic::Level::All;   // 默认：全部
    if (!LogLevelLogic::ParseLevel(value, lv)) {
        std::cout << "[logger] 取值非法: '" << value
                  << "'（应为 all 或 error），按默认全部开启\n";
        lv = LogLevelLogic::Level::All;
    }
    Params::logLevel = lv;
    std::cout << "[logger] 日志已开启，等级: " << LogLevelLogic::Describe(lv) << "\n";
}

int main(int argc, char* argv[])
{
    // 崩溃捕获必须是**第一件事**：后面的控制台切换 / 参数解析 / 线程创建 /
    // Python 初始化出任何问题，都要能在磁盘上留下一份现场。
    const CrashOptions crashOpt = ApplyCrashOptions(argc, argv);
    if (crashOpt.enabled) {
        CrashGuard::Install(crashOpt.logPath);
        CrashGuard::SetDumpEnabled(crashOpt.dump);
        CrashGuard::SetPhase("main-start");
    }

    // 顶层兜底：任何**逃逸出 main** 的 C++ 异常都在这里落地成日志，
    // 而不是让 CRT 直接 terminate 闪退。
    // （线程里逃逸的异常走 std::terminate，由 CrashGuard 注册的处理器接住。）
    try {
        // 工作线程（engine.exit()/TanLobbyGameCtx::doExit）只置退出请求，
        // 这里在主线程读到后返回其退出码，走正常析构而不是从工作线程 exit。
        const int rc = VectorMain(argc, argv);
        if (Params::exitRequested.load(std::memory_order_acquire))
            return Params::exitCode.load(std::memory_order_relaxed);
        return rc;
    }
    catch (const std::exception& e) {
        CrashGuard::ReportFatal("main",
            std::string("uncaught C++ exception: ") + typeid(e).name() + " : " + e.what());
    }
    catch (...) {
        CrashGuard::ReportFatal("main", "uncaught non-std C++ exception");
    }
    return 3;
}

static int VectorMain(int argc, char* argv[])
{
    // 控制台先切到 UTF-8 + VT 模式：工程用 /utf-8 编译，窄字符串字面量即 UTF-8 字节，
    // 且 Logger 会发出 ANSI 颜色码，必须让控制台解释而不是原样打印成 "[0m"。
    VectorConsole::SetupOutput();
    atexit(VectorConsole::RestoreOutput);

    // 进程收尾：先停事件工作线程池（若已创建），再恢复控制台。
    // 池里是 detached 线程，收尾阶段若仍在跑 Python 回调，会在解释器/静态对象
    // 析构过程中触碰已失效的状态 —— shutdown() 置停止位并**有界等待**它们退出。
    // ⚠ 用 existingInstance() 而不是 instance()：配置校验失败的早期退出路径
    //    根本没建过池，用 instance() 会平白起 2~8 个线程再立刻关掉。
    // atexit 是 LIFO，本处理函数在 RestoreOutput 之前执行。
    atexit([] {
        if (EventWorkerPool* pool = EventWorkerPool::existingInstance()) {
            pool->shutdown();
        }
        // 超时看门狗调度器同为「detached tick 线程 + 刻意不析构的单例」，
        // 收尾时置停止位使其尽快从 wait 中退出（幂等；从未创建过则跳过）。
        if (TimeoutWatchService* svc = TimeoutWatchService::existingInstance()) {
            svc->shutdown();
        }
    });

    // --netcheck[=秒]：只解析参数、不接管进程 —— 链路数据要等连上服务端之后才有，
    // 真正的采样与输出在 ConnectInstance 的接收线程里（见 ApplyNetCheckOption 说明）。
    if (!ApplyNetCheckOption(argc, argv)) {
        return 2;
    }

    // （Windows 下与原来的 timeBeginPeriod(1) / SetPriorityClass(HIGH_PRIORITY_CLASS)
    //  逐字等价；Linux/Android 侧分别为 no-op / best-effort，见 platform/PlatformThread.h）。
    platform::RaiseTimerResolution();
    platform::RaiseProcessPriority();
#ifdef _WIN32
    // stdout/stderr 设二进制模式：非控制台（重定向到文件/管道）路径下避免 CRT 做 ANSI 转换破坏 UTF-8。
    // 控制台路径的 UTF-8 代码页已由上面的 VectorConsole::SetupOutput() 设置，这里重复设置是无害的。
    _setmode(_fileno(stdout), _O_BINARY);
    _setmode(_fileno(stderr), _O_BINARY);
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);
#endif

    //config__INIT
    bool _start_nethernet = false;
    bool _tan_lobby = false;
    bool _tan_host = false;
    bool _config_ctx_start_host_game = false;
    bool _nt_sdk_start = false;
    bool _ui = true;    // terminal UI is ON by default; --no-ui turns it off
    bool _mouseScroll = true;   // UI 默认接管鼠标：滚轮 + 右侧滚动条拖动（F7 可切回划选）
    bool _uiDump = false;       // --ui-dump: also write ui_diag.txt (debug only)
    std::string event_name;
    std::string config_file = "mc.cfg";
    std::string skin_data_path = "";
    std::string skin_model_path = "";
    std::string XUID = "";
    std::string NUID = "";

    std::string client_data_path = "skin_data.json";
    std::string client_data = "";
    std::string operator_name = "";

	Params::g79 = false;
	Params::disout = false;
	Params::logger = false;
	Params::script_mcp = true;
	Params::extra_callbacks = true;
	Params::dislog = false;
	// ⚠ 这两个**没有**命令行参数，一律由 Python 侧函数 tools.pos_sync / tools.pos_gravity
	//   在运行时热切换（插件按场景选，不是启动期部署选项）。这里只登记默认值。
	Params::pos_sync = true;
	Params::pos_gravity = false;
	// tools.fly_enable / fly_raw_flags 在运行时热切换（插件按场景选，不是部署选项）。
	// 默认关意味着 runLoopAuthInput 的出站 PlayerAuthInput 与改造前逐字节一致。
	Params::fly_enabled = false;
	Params::fly_heartbeat_owned = false;
	Params::fly_raw_flags_mode = 0;
    //end__config__INIT

	if (argc > 1 || FileUtils::fileExists(config_file)) {
		std::vector<std::string> parm;
		for (size_t i = 0; i < argc; i++)
		{
			parm.push_back(std::string(argv[i]));
		}
        Params::params = parm;
        // 「只退额外回调注册」的独立标记：与 --impl 分属两个层次（见解析收口处）。
        bool noExtraCallbacks = false;
		for (size_t i = 0; i < argc; i++)
		{
			if (parm[i] == "--pause") {
				std::cin.get();
			}
			if (parm[i] == "--disout") {
				Params::disout = true;
			}
            if (parm[i] == "--logger") {
                // 裸 --logger = 全部（走同一函数，与 --logger=all 天然一致）
                ApplyLoggerOption("all");
            }
            else if (parm[i].rfind("--logger=", 0) == 0) {
                // --logger=all | --logger=error
                ApplyLoggerOption(parm[i].substr(9));
            }
            if (parm[i] == "--verbose") {
                // 打开 VERBOSE（逐包/高频诊断）类别。独立维度：与 logLevel 并列，
                // 由解析收口处的 setVerbose 灌入 Logger，各处 initialize() 冲不掉它。
                // 隐含把总开关也打开，否则「开了 verbose 却看不到日志」反直觉。
                Params::logger = true;
                Params::logVerbose = true;
            }
            if (parm[i] == "--text-trace") {
                // 调试用：线格式诊断（Text 与 CommandRequest 的收发原文 / 判定布局 /
                // 未消费尾部）写入 text_wire.log。默认关闭——热路径只留一次布尔判断，
                // 不拼 hex 字符串、不开文件、不进互斥量。
                Params::textTrace = true;
                std::cout << "[text-trace] 线格式调试输出已开启（text_wire.log）\n";
            }
            if (parm[i] == "--server-trace") {
                // 入站包记录（默认关闭）：服务端每个包写 server_packets.log，
                // 64 MiB 上限、独立写线程。被踢/断线取证时显式打开。
                Params::serverTrace = true;
                std::cout << "[rx-trace] 服务端入站包记录已开启（server_packets.log）\n";
            }
            if (parm[i] == "--server-trace-full") {
                // 关闭按包号限流：PyRpc(200)/MovePlayer(19) 也逐条记。
                // 只在确有必要（如要数清某个周期性包的完整时序）时开 —— 实测一次
                // 导入这两类占 67% 的行数，会把 64 MiB 额度快速烧光。
                Params::serverTrace = true;
                Params::serverTraceFull = true;
                std::cout << "[rx-trace] 记录已设为全量（不限流，文件额度消耗很快）\n";
            }
            if (parm[i] == "--no-server-trace") {
                // 默认即关闭；保留该参数用于 mc.cfg 里批量开诊断后再单独关掉本项。
                Params::serverTrace = false;
            }
            if (parm[i] == "--dislog") {
                Params::dislog = true;
            }
            if (parm[i] == "--ui") {
                _ui = true;         // still accepted; UI is on by default
            }
            if (parm[i] == "--no-ui") {
                _ui = false;
            }
            if (parm[i] == "--mouse-scroll") {
                // 兼容旧参数：UI 现在默认接管鼠标以支持滚轮 + 右侧滚动条拖动。
                _mouseScroll = true;
            }
            if (parm[i] == "--no-mouse-scroll") {
                // 保留控制台自带的拖拽选中 + 右键复制；滚动条仍显示，但不可拖动。
                _mouseScroll = false;
            }
            if (parm[i] == "--ui-dump") {
                // 让 --ui-demo 每秒把真实控制台几何写进 ui_diag.txt，用于在
                // 看不到窗口的机器上核对布局。默认关闭：定时写盘刷同一份文件
                // 收益很低，还会跟控制台句柄抢时序。
                _uiDump = true;
            }
            if (parm[i] == "--auto_auth_input") {
                // A3：opt-in —— 开启周期性 PlayerAuthInput 心跳（默认关，不改变默认值）。
                Params::AutoAuthInput = true;
            }
            if (parm[i] == "--no_request_chunk") {
                Params::RequestChunkRadius = true;
            }
            if (parm[i] == "--no-extra-callbacks") {
                // 只退掉「额外回调注册」这一层；impl 不动。
                // ⚠ 不要在这里直接写 Params::extra_callbacks —— 它在解析收口处统一派生，
                //   两处都写会让「谁生效」取决于参数顺序。
                noExtraCallbacks = true;
            }
            if (parm[i] == "--impl") {
                if (!((i + 1) > (argc - 1))) {
                    ApplyImplOption(parm[i + 1]);
                }
                else {
                    std::cout << "[impl] --impl 缺少取值（应为 cpp 或 python）\n";
                }
            }
            else if (parm[i].rfind("--impl=", 0) == 0) {
                ApplyImplOption(parm[i].substr(7));
            }
			if (parm[i] == "--script_mcp") {
				ConfigLoader::use_mcp = true;
			}
            if (parm[i] == "--start_from_launcher=1") {
                _nt_sdk_start = true;
            }
            if (parm[i] == "--start_nethernet") {
                _start_nethernet = true;
            }
            if (parm[i] == "--tan_lobby") {
                _tan_lobby = true;
            }
            if (parm[i] == "--tan_host") {
                _tan_host = true;
            }
            // 本地联机房主建房参数（启动器算好的 JSON：房间信息/传输服/密钥/转服目标）。
            if (parm[i] == "--TanHostInfo") {
                if (!((i + 1) > (argc - 1))) {
                    Params::TanHostInfo = parm[i + 1];
                }
            }
            if (parm[i] == "--TanHostInfoFile") {
                if (!((i + 1) > (argc - 1))) {
                    Params::TanHostInfo = FileUtils::FileConetnt(parm[i + 1]);
                }
            }
            // 本地联机进房参数（启动器算好的 JSON：房间信息/传输服候选/RakNet 密钥）。
            if (parm[i] == "--TanJoinInfo") {
                if (!((i + 1) > (argc - 1))) {
                    Params::TanJoinInfo = parm[i + 1];
                }
            }
            if (parm[i] == "--dump-python-api") {
                Params::DumpPythonApi = true;
            }
            // 候选节点/端口展开后 JSON 会超过 Windows 命令行 32KB 上限
            // （启动器报「文件名或扩展名太长」），改为从文件读取。
            if (parm[i] == "--TanJoinInfoFile") {
                if (!((i + 1) > (argc - 1))) {
                    Params::TanJoinInfo = FileUtils::FileConetnt(parm[i + 1]);
                }
            }
            if (parm[i] == "--SignalingSeedB64") {
                if (!((i + 1) > (argc - 1))) {
                    Params::SignalingSeedB64 = parm[i + 1];
                }
            }
            if (parm[i] == "--SignalingTicketB64") {
                if (!((i + 1) > (argc - 1))) {
                    Params::SignalingTicketB64 = parm[i + 1];
                }
            }
            if (parm[i] == "--do_main") {
                if (!((i + 1) > (argc - 1))) {
                    _config_ctx_start_host_game = true;
                    event_name = parm[i + 1];
                }
            }
            if (parm[i] == "--HostNethernetId") {
                if (!((i + 1) > (argc - 1))) {
                    Params::HostNethernetId = parm[i + 1];
                }
            }
            if (parm[i] == "--FromNethernetId") {
                if (!((i + 1) > (argc - 1))) {
                    Params::FromNethernetId = parm[i + 1];
                }
            }
            if (parm[i] == "--xuid") {
                if (!((i + 1) > (argc - 1))) {
                    XUID = parm[i + 1];
                }
            }
            if (parm[i] == "--operator_uid") {
                if (!((i + 1) > (argc - 1))) {
                    NUID = parm[i + 1];
                }
            }
			if (parm[i] == "--DisplayName") {
				if (!((i + 1) > (argc - 1))) {
					Params::DisplayName = WindowsEncodingConverter::gbkToUtf8(parm[i + 1]);
				}
			}
			if (parm[i] == "--UserID") {
				if (!((i + 1) > (argc - 1))) {
					Params::UserID = parm[i + 1];
				}
			}
			if (parm[i] == "--EngineVersion") {
				if (!((i + 1) > (argc - 1))) {
					Params::EngineVersion = parm[i + 1];
				}
			}
			if (parm[i] == "--PatchVersion") {
				if (!((i + 1) > (argc - 1))) {
					Params::PatchVersion = parm[i + 1];
				}
			}
			if (parm[i] == "--NeteaseServerID") {
				if (!((i + 1) > (argc - 1))) {
					Params::NeteaseServerID = parm[i + 1];
				}
			}
			if (parm[i] == "--ServerIP") {
				if (!((i + 1) > (argc - 1))) {
					Params::ServerIP = parm[i + 1];
				}
			}
			if (parm[i] == "--ServerPort") {
				if (!((i + 1) > (argc - 1))) {
					// 非数字/越界参数会让 stoi 抛异常，main 未捕获即闪退；
					// 兜底 = 保留默认端口并告警（与 TanGame.cpp 的 stoull 同法）。
					//
					// 光兜异常还不够：stoi 能吃下 "19132abc"（只解析前缀）和 -1 / 70000（合法 int，
					// 但传给 RakPeer::Connect(unsigned short) 时被静默截断：-1 -> 65535、
					// 70000 -> 4464）。结果是「连到别的端口」而不是「参数不对」，日志里看不出来。
					// 这几条边界与 room_info.port 的配置路径一致（那里要求 1..65535）。
					char* end = nullptr;
					errno = 0;
					const long parsedPort = strtol(parm[i + 1].c_str(), &end, 10);
					if (end == parm[i + 1].c_str() || *end != '\0' || errno == ERANGE ||
						parsedPort < 1 || parsedPort > 65535) {
						LOG(LOG_WARN, "[Main] --ServerPort '", parm[i + 1],
							"' is not a valid port (1..65535), ignored");
					}
					else {
						Params::ServerPort = static_cast<int>(parsedPort);
					}
				}
			}
			if (parm[i] == "--ExpandParams") {
				if (!((i + 1) > (argc - 1))) {
					Params::Expand = parm[i + 1];
				}
			}
			if (parm[i] == "--PluginDir") {
				if (!((i + 1) > (argc - 1))) {
					Params::plugin_dir = parm[i + 1];
				}
			}
			if (parm[i] == "--AuthServerUrl") {
				if (!((i + 1) > (argc - 1))) {
					Params::AuthServerUrl = parm[i + 1];
				}
			}
			if (parm[i] == "--MD5Token") {
				if (!((i + 1) > (argc - 1))) {
					Params::MD5Token = Base64Cpp::base64_decode(parm[i + 1]);
				}
			}
            if (parm[i] == "--skin_image_path") {
                if (!((i + 1) > (argc - 1))) {
                    skin_data_path = parm[i + 1];
                }
            }
            if (parm[i] == "--skin_model_path") {
                if (!((i + 1) > (argc - 1))) {
                    skin_model_path = parm[i + 1];
                }
            }
            if (parm[i] == "--operator_name") {
                if (!((i + 1) > (argc - 1))) {
                    operator_name = parm[i + 1];
                }
            }
            if (parm[i] == "--operator_client_data") {
                if (!((i + 1) > (argc - 1))) {
                    client_data_path = parm[i + 1];
                }
            }
			if (parm[i] == "--g79") {
				Params::g79 = true;
			}
            if (parm[i] == "--config") {
                if (!((i + 1) > (argc - 1))) {
                    config_file = parm[i + 1];
                }
            }
            if (parm[i] == "--protocol") {
                if (!((i + 1) > (argc - 1))) {
                    // 同 --ServerPort：stoul 对非数字/越界抛异常，须兜底防闪退。
                    // 但 stoul 只解析前缀，"--protocol 898x" 会被静默当成 898、
                    // "--protocol -1" 会回绕成 4294967295 —— 两者都表现为「协议号看着填了、
                    // 服务端却在握手时把连接踢掉」。这里改成整串必须是纯数字。
                    char* end = nullptr;
                    errno = 0;
                    const unsigned long parsedProto = strtoul(parm[i + 1].c_str(), &end, 10);
                    if (end == parm[i + 1].c_str() || *end != '\0' || errno == ERANGE ||
                        parsedProto == 0 || parsedProto > 0xFFFFFFFFul) {
                        LOG(LOG_WARN, "[Main] --protocol '", parm[i + 1], "' is not a valid number, ignored");
                    }
                    else {
                        MinecraftBedrockProtocolVersion = static_cast<unsigned int>(parsedProto);
                        // 同步 GameVersion：860 -> 1.21.120、898 -> 1.21.130；
                        // 否则登录链里的 GameVersion 与协议号不一致会被服务端拒绝。
                        const std::string before = MinecraftBedrockGameVersion;
                        MinecraftBedrockGameVersion = GameVersionForProtocol(MinecraftBedrockProtocolVersion);
                        // 未登记的协议号不会改 GameVersion（不是错误，只是没验证过），
                        // 但这正是「连上去立刻被踢」的常见成因，必须留一条可 grep 的告警。
                        if (MinecraftBedrockGameVersion == before && parsedProto != 860 && parsedProto != 898) {
                            LOG(LOG_WARN, "[Main] --protocol ", MinecraftBedrockProtocolVersion,
                                " is not verified (known: 860 / 898); GameVersion stays '",
                                MinecraftBedrockGameVersion, "'");
                        }
                    }
                }
            }
		}

        // ── 参数解析收口：实现通道的唯一权威 ────────────────────────────────
        // 派生规则本身在 Core/ImplSwitch.h 的 Resolve()（纯逻辑、可独立编译进
        // 对照实验）；这里只负责把结果写回 Params。
        // ① impl = Python 覆盖面最大 ⇒ 连额外回调注册一起交回 Python；
        // ② --no-extra-callbacks 只退「额外回调注册」，impl 保持默认 Cpp；
        // ③ Params::extra_callbacks 全工程只有这一处赋值点（另加默认值一处）。
        bool finalUseCpp = true;
        bool finalExtraCallbacks = true;
        ImplSwitchLogic::Resolve(Params::UseCpp(), noExtraCallbacks,
                                 finalUseCpp, finalExtraCallbacks);
        Params::impl = finalUseCpp ? Params::ImplMode::Cpp : Params::ImplMode::Python;
        Params::extra_callbacks = finalExtraCallbacks;

        // ── 日志等级/VERBOSE 收口：把唯一权威灌进 Logger ────────────────────
        // 幂等，且必须在这里（而不是各处 initialize() 里）：initialize() 只重置
        // **类别掩码**，等级与 VERBOSE 都是独立维度 —— 混在一起写会被那几处
        // initialize() 冲掉。
        Logger::getInstance().setLevel(Params::logLevel);
        Logger::getInstance().setVerbose(Params::logVerbose);

		if (!enableVTMode()) {
			// S38：原来「控制台不支持 ANSI」就整体跳过 Logger 初始化 —— 于是
			// --logger 在重定向/老终端/CI 里完全失效（日志一条不输出，排查全靠猜）。
			// 两条路径都必须初始化 Logger：ANSI 只影响颜色序列，不影响文本输出；
			// Logger 自身按「无 ANSI」输出纯文本即可。
			if (Params::logger) {
				Logger::getInstance().initialize();
			}
		}
		else {
			if (Params::logger) {
				Logger::getInstance().initialize();
				//rtc::InitLogger(rtc::LogLevel::Debug);
			}
		}
		// --ui-demo previews the three states without connecting to a server,
		// so the animation and the fixed-header / scrollable-pane layout can be
		// verified standalone.
		bool _uiDemo = false;
		for (const auto& s : Params::params) {
			if (s == "--ui-demo") { _uiDemo = true; _ui = true; }
		}

		if (_ui) {
			// The log pane shows whatever the program writes to stdout/stderr --
			// in particular the Python plugins' print() output, which always
			// goes to fd 1 regardless of settings. The program's own Logger is
			// NOT forced on: it stays governed by --logger, so without that flag
			// no program log lines appear in the pane.
			if (VectorUI::ConsoleInit(_mouseScroll)) {
				VectorUI::Start(30);
				// Many early-return paths below (return) and infinite loops; make sure
				// the render thread is joined and the console restored.
				atexit([]() { VectorUI::Stop(); VectorUI::ConsoleShutdown(); });
			} else {
				_ui = false;   // no real console (redirected): run without the UI
			}
		}

		if (_uiDemo) {
			Params::logger = true;
			Logger::getInstance().initialize();
			auto t0 = std::chrono::steady_clock::now();
			int lastPhase = -1, lastSecond = -1;
			while (true) {
				int secs = (int)std::chrono::duration_cast<std::chrono::seconds>(
					std::chrono::steady_clock::now() - t0).count();
				int phase = (secs / 5) % 3;   // 5 seconds per state
				if (phase != lastPhase) {
					lastPhase = phase;
					VectorUI::TaskReset();
					if (phase == 1) {
						VectorUI::TaskBegin();
						VectorUI::TaskBegin();          // 2 tasks -> Busy
					}
					else if (phase == 2) {
						for (int i = 0; i < 3; ++i) VectorUI::TaskBegin();   // >=3 -> Portal
					}
				}
				if (secs != lastSecond) {
					lastSecond = secs;
					LOG(LOG_INFO, "[Demo] t=", secs, "s  state=", VectorUI::StateName(VectorUI::CurrentState()),
						"  tasks=", VectorUI::ActiveTasks());
					// Diagnose the real console geometry only on demand: writing
					// it on a timer rewrote the same file forever. Pass
					// --ui-dump to snapshot once per second instead.
					if (_uiDump) VectorConsole::DumpDiagnostics("ui_diag.txt");
				}
				std::this_thread::sleep_for(std::chrono::milliseconds(50));
			}
		}
		Logger::getInstance().log_("[Device Lost] The graphics context was gained", LOG_WARN);

        // ★ 本地联机房主模式（--tan_host）：独立进程，不初始化游戏客户端 / Python /
        // 登录链。只做「Tan 建房 + NetherNet 监听 + 最小 MC 会话」，客人 Login 后转服。
        if (_tan_host) {
            CrashGuard::SetPhase("tan-host");
            if (Params::TanHostInfo.empty()) {
                LOG(LOG_ERROR, "[Main] Tan Host mode requires --TanHostInfo"
                    "（请使用启动器的「建房」按钮）");
                return 1;
            }
            return TanHostRun(Params::TanHostInfo);
        }

		//Logger::getInstance().log(LOG_INFO, "[Main] Application starting...");
		LOG(LOG_INFO, "[Main] Command line arguments: ", argc);
		LOG(LOG_INFO, "[Main] Logger enabled: ", Params::logger);
		LOG(LOG_INFO, "[Main] Script MCP: ", Params::script_mcp);
		LOG(LOG_INFO, "[Main] Platform mode (g79): ", Params::g79);

#ifdef Linker_EnvSdk

#endif
#ifdef Linker_NtUniSdk
#endif // DEBUG

        LOG(LOG_FILE, "[Main] Loading configuration...");
        ConfigLoader::LoadConfig(client_data_path);
        LOG(LOG_FILE, "[Main] Configuration loaded successfully");
        if (FileUtils::fileExists(config_file)) {
            std::string loader_config = FileUtils::FileConetnt(config_file);
            Json::CharReaderBuilder reader;
            Json::Value root;
            std::string errs;

            std::istringstream s(loader_config);
            if (!Json::parseFromStream(reader, s, &root, &errs)) {
                LOG(LOG_ERROR, "[config] Failed to parse startup configuration file.");
                return 1;
            }
            if (root.isMember("room_info")) {
                const Json::Value& room = root["room_info"];
                // S39：原来直接 asString()/asInt() —— 字段缺失时 jsoncpp 返回空串/0，
                // 端口 0 会一路传到 RakPeer::Connect（行为不可预期），IP 为空则连接
                // 立刻失败但日志里看不出根因。这里按「显式配置」做最小校验：
                // 缺失/类型不符 → 记一条 ERROR 并保留命令行已解析的值；
                // 取到端口但越界 → 同样拒绝采用（保留原值）。
                if (room.isMember("ip") && room["ip"].isString() && !room["ip"].asString().empty()) {
                    const std::string ip = room["ip"].asString();
                    // 只挡明显非法：真实 IPv4/IPv6/域名形态不做完整校验（连接层会报错）。
                    if (ip.find_first_of(" \t\r\n") != std::string::npos) {
                        LOG(LOG_ERROR, "[config] room_info.ip contains whitespace, ignored: '", ip, "'");
                    } else {
                        Params::ServerIP = ip;
                    }
                } else {
                    LOG(LOG_ERROR, "[config] room_info.ip missing or not a non-empty string, ignored");
                }
                if (room.isMember("port") && room["port"].isInt()) {
                    const int port = room["port"].asInt();
                    if (port >= 1 && port <= 65535) {
                        Params::ServerPort = port;
                    } else {
                        LOG(LOG_ERROR, "[config] room_info.port out of range (1..65535), ignored: ", port);
                    }
                } else {
                    LOG(LOG_ERROR, "[config] room_info.port missing or not an integer, ignored");
                }
            }
            else {
                LOG(LOG_ERROR, "[config] Failed to start configuration file parsing: no room_info");
            }
            if (root.isMember("player_info")) {
                // 身份凭据以命令行优先：启动器（start.py）每次登录传进来的 --UserID /
                // --MD5Token 才是本次会话的新凭据，而 mc.cfg 很可能是上次运行残留 ——
                // 被旧 token 覆盖会让在线接口一律 code=10「请先登录」。
                if (Params::UserID.empty()) {
                    Params::UserID = root["player_info"]["user_id"].asString();
                }
                if (Params::DisplayName.empty()) {
                    Params::DisplayName = root["player_info"]["user_name"].asString();
                }
                if (Params::GetToken().empty()) {
                    Params::SetToken(Base64Cpp::base64_decode(root["player_info"]["token"].asString()));
                }
                operator_name = root["player_info"]["operator_name"].asString();
            }
            else {
                LOG(LOG_ERROR, "[config] Failed to start configuration file parsing: no player_info");
            }
            if (root.isMember("misc")) {
                Params::AuthServerUrl = root["misc"]["auth_server_url"].asString();
                Params::launcher_port = root["misc"]["launcher_port"].asInt();
                Params::EngineVersion = root["misc"]["engine_version"].asString();
                Params::PatchVersion = root["misc"]["patch_version"].asString();
                Params::NeteaseServerID = root["misc"]["netease_sid"].asString();
                Params::g79 = root["misc"]["g79"].asBool();
                client_data = FileUtils::FileConetnt(root["misc"]["client_data_path"].asString());
            }
            else {
                LOG(LOG_ERROR, "[config] Failed to start configuration file parsing: no misc");
            }
            if (root.isMember("skin_info")) {
                skin_data_path = root["skin_info"]["skin"].asString();
                skin_model_path = root["skin_info"]["model"].asString();
            }
            else {
                LOG(LOG_ERROR, "[config] Failed to start configuration file parsing: no skin_info");
            }
        }
        if (client_data.empty()) {
            client_data = ConfigLoader::SkinData;
            if (!skin_data_path.empty() || !skin_model_path.empty()) {
                if (operator_name.empty()) {
                    operator_name = Params::DisplayName;
                }
                client_data = MinecraftClientDataUtils::GetClientData(skin_data_path, skin_model_path, operator_name);
            }
        }
        // 协议号与登录链里的 GameVersion 必须一致：外部给的这两份 JSON（mc.cfg 的
        // client_data_path、skin_data.json 的 SkinData）带着上游写死的版本号，
        // --protocol 切到 860/898 的另一端时会把旧版本发上去被服务端拒绝。
        // SkinData 单独覆写是因为 Python 实现路径（engine.cpp 的登录）直接用它，不走 client_data。
        ConfigLoader::SkinData = MinecraftClientDataUtils::ForceGameVersion(ConfigLoader::SkinData);
        client_data = MinecraftClientDataUtils::ForceGameVersion(client_data);
        LOG(LOG_SCRIPTING, "[Main] Initialize ClientInstance.");
        // 经统一收口安装：与 engine.disconnect()/重连的「摘除 + 退役」共用一把锁，
        // 保证「读指针 + 加租约」不会撞上正在析构的对象（见 ClientInstance::Lease）。
        g_client_install(new ClientInstance());

		LOG(LOG_SCRIPTING, "[Main] Starting Python runtime...");
	    CrashGuard::SetPhase("python-init");
	    PythonRuntime::startUp();
		LOG(LOG_SCRIPTING, "[Main] Python runtime initialized");
	    CrashGuard::SetPhase("python-ready");

        // --dump-python-api：只导出各扩展模块的函数清单，不登录/不进服。
        if (Params::DumpPythonApi) {
            // Python 运行时由启动线程持有 GIL（见 PythonRuntime 的 PyGILState_Ensure），
            // 这里直接调 PyRun_SimpleString 会因无 GIL 崩溃，必须先取 GIL。
            PyGILState_STATE gil = PyGILState_Ensure();
            PyRun_SimpleString(
                "import json, sys\n"
                "mods = ['engine', 'tooldelta', 'prism', 'neolib', 'client_instance',\n"
                "        'packets', 'pkt', 'nbt', 'game_state', 'setting', 'utility',\n"
                "        '_client', '_raknet', '_websocket', 'aes', 'mod_log',\n"
                "        'api_errors', 'easy_utils', 'tan_lobby_game_clicpp_wrapper',\n"
                "        '_chacha', 'rotor', 'fop', 'tools']\n"
                "out = {}\n"
                "for name in mods:\n"
                "    m = sys.modules.get(name)\n"
                "    if m is not None:\n"
                "        out[name] = sorted(n for n in dir(m) if not n.startswith('_'))\n"
                "open('python_api_dump.json', 'w', encoding='utf-8').write(\n"
                "    json.dumps(out, ensure_ascii=False, indent=1))\n");
            PyGILState_Release(gil);
            LOG(LOG_INFO, "[Main] python API dump written: python_api_dump.json");
            return 0;
        }

        // 账号级周期上报：get-currency-online(5min) / authentication/update(5min，
        // 顺带刷新本地 token 与 entity_id)。这里只起等待线程，真正的首轮刷新在
        // 「StartGame 包到达」时（CallbackManager::onStartGame -> NotifyGameStarted）：
        // 那一刻登录链已结束，token 必然就绪，提前刷新既安全又让 token 更新更及时。
        // 唤醒后凭据若尚未就绪会最多等 30 秒，仍为空才退出（不做任何请求）。
        OnlineReport::Start();
		
		//Logger::getInstance().log(LOG_WARN, "该分发版本未接入python，可能遇到未知错误。");
        if (_tan_lobby) {
            // ★ 本地联机（Tan Lobby）：启动器已完成 HTTP 查房/选服/密钥派生，
            // C++ 只走 Tan RakNet 进房拿信令参数，再复用 NetherNet 信令/WebRTC。
            LOG(LOG_INFO, "[Main] Tan Lobby mode - entering room first");
            CrashGuard::SetPhase("tan-lobby");
            if (Params::TanJoinInfo.empty()) {
                LOG(LOG_ERROR, "[Main] Tan Lobby mode requires --TanJoinInfo（请使用启动器的「本地联机」按钮）");
                return 1;
            }
            if (Params::DisplayName.empty() || Params::UserID.empty() ||
                Params::GetToken().empty()) {
                LOG(LOG_ERROR, "[Main] Tan Lobby mode missing required account params");
                return 1;
            }
            if (Params::SignalingSeedB64.empty() || Params::SignalingTicketB64.empty()) {
                LOG(LOG_ERROR, "[Main] Tan Lobby mode requires --SignalingSeedB64 / --SignalingTicketB64");
                return 1;
            }

            std::string md5_token_b64 = Base64Cpp::base64_encode(Params::GetToken());
            // Tan RakNet 连接不依赖 OpenSSL；HTTPS 查房已移到启动器，这里不再初始化 SSL。
            TanLobbyAccess access = TanLobbyJoin(Params::TanJoinInfo, 15000);
            if (!access.ok) {
                LOG(LOG_ERROR, "[Main] Tan Lobby enter failed: ", access.error);
                return 1;
            }

            TanLobbyWriteStatus("login-local", "");
            LoginSession session = LoginAuth::LoginLocal(
                Params::DisplayName, Params::UserID, client_data, XUID, NUID);
            if (!session.valid()) {
                LOG(LOG_ERROR, "[Main] LoginLocal failed");
                return 1;
            }

            TanLobbyWriteStatus("nethernet-start",
                access.signaling_ip + ":" + std::to_string(access.signaling_port));

            g_client_instance->startUp_NetherNet(
                std::move(session),
                access.host_nethernet_id, access.client_nethernet_id, md5_token_b64,
                access.signaling_ip, access.signaling_port, access.user_unique_id,
                Params::SignalingSeedB64, Params::SignalingTicketB64);
            CrashGuard::SetPhase("nethernet-signaling");
            WaitForever();
        }
        else if (_start_nethernet) {
            // ★ 新:LAN/NetherNet 路径
            LOG(LOG_INFO, "[Main] NetherNet mode - direct startup");

            // 检查必填参数
            // token 运行期会被 OnlineReport 的刷新线程改写，这里走加锁访问器取快照。
            if (Params::DisplayName.empty() || Params::UserID.empty() ||
                Params::GetToken().empty()) {
                LOG(LOG_ERROR, "[Main] NetherNet mode missing required params");
                return 1;
            }

            std::string host_nid = Params::HostNethernetId;
            std::string from_nid = Params::FromNethernetId;
            std::string sig_ip = Params::ServerIP;     // 复用 --ServerIP
            int         sig_port = Params::ServerPort;   // 复用 --ServerPort
            // UserID 是必填参数但取值任意字符串：非数字会让 stoul 抛异常，
            // 未捕获即在启动处闪退。按「必填参数非法」处理，与上面
            // missing required params 分支同一出口。
            uint32_t    uid = 0;
            try {
                uid = (uint32_t)std::stoul(Params::UserID);
            }
            catch (const std::exception&) {
                LOG(LOG_ERROR, "[Main] NetherNet mode --UserID '", Params::UserID, "' is not a number");
                return 1;
            }
            std::string md5_token_b64 = Base64Cpp::base64_encode(Params::GetToken());

            SSL_library_init();
            OpenSSL_add_all_algorithms();

            // 本地登录
            LoginSession session = LoginAuth::LoginLocal(
                Params::DisplayName, Params::UserID, client_data, XUID, NUID);
            if (!session.valid()) {
                LOG(LOG_ERROR, "[Main] LoginLocal failed");
                return 1;
            }

            g_client_instance->startUp_NetherNet(
                std::move(session),
                host_nid, from_nid, md5_token_b64,
                sig_ip, sig_port, uid,
                Params::SignalingSeedB64, Params::SignalingTicketB64);
            CrashGuard::SetPhase("nethernet-signaling");
            WaitForever();
        }
        else if (!_config_ctx_start_host_game && !_nt_sdk_start) {
            // 原 RakNet 公网服路径
        }
        else {
            // 原 Python 脚本路径
        }

		if (!_config_ctx_start_host_game && !_nt_sdk_start) {
			LOG(LOG_INFO, "[Main] Preparing authentication chain pair...");
			CrashGuard::SetPhase("login-auth");
			ChainPair Pair;
			Pair.AuthServerUrl = Params::AuthServerUrl;
			Pair.DisplayName = Params::DisplayName;
			Pair.EngineVersion = Params::EngineVersion;
			Pair.PatchVersion = Params::PatchVersion;
			Pair.MD5Token = Params::GetToken();
			Pair.UserID = Params::UserID;
			Pair.NeteaseServerID = Params::NeteaseServerID;
			LOG(LOG_INFO, "[Main] ChainPair configured:");
			// DisplayName / UserID 是账号身份，原文落日志等于把账号写进磁盘。
			LOG(LOG_INFO, "[Main] - Account: <redacted>");
			LOG(LOG_INFO, "[Main] - EngineVersion: ", Pair.EngineVersion);
			LOG(LOG_INFO, "[Main] - PatchVersion: ", Pair.PatchVersion);
			LOG(LOG_INFO, "[Main] - ServerID: ", Pair.NeteaseServerID);
			LOG(LOG_INFO, "[Main] - AuthServer: ", Pair.AuthServerUrl);
			if (Pair.NeteaseServerID.empty()) {
				LOG(LOG_ERROR, "[Main] Validation failed: serverid is empty");
				cout << "the serverid is empty";
				return 1;
			}
			if (Pair.AuthServerUrl.empty()) {
				LOG(LOG_ERROR, "[Main] Validation failed: authserver is empty");
				cout << "the authserver is empty";
				return 1;
			}
			if (Pair.DisplayName.empty()) {
				LOG(LOG_ERROR, "[Main] Validation failed: name is empty");
				cout << "the name is empty";
				return 1;
			}
			if (Pair.EngineVersion.empty()) {
				LOG(LOG_ERROR, "[Main] Validation failed: engine version is empty");
				cout << "the engine version is empty";
				return 1;
			}
			if (Pair.MD5Token.empty()) {
				LOG(LOG_ERROR, "[Main] Validation failed: token is empty");
				cout << "the token is empty";
				return 1;
			}
			if (Pair.UserID.empty()) {
				LOG(LOG_ERROR, "[Main] Validation failed: uid is empty");
				cout << "the uid is empty";
				return 1;
			}
			LOG(LOG_INFO, "[Main] ChainPair validation passed");
			LOG(LOG_INFO, "[Main] Initializing OpenSSL...");
			SSL_library_init();
			OpenSSL_add_all_algorithms();
			LOG(LOG_INFO, "[Main] OpenSSL initialized");
			LOG(LOG_INFO, "[Main] Authenticating with server...");

            PythonEventEngine e;
            e.trigger("on_start_ready");
            LoginSession session = LoginAuth::Login(Pair, client_data);
            if (session.valid()) {
                CrashGuard::SetPhase("raknet-connect");
                g_client_instance->startUp(std::move(session), Params::ServerIP, Params::ServerPort);
                //LOG(LOG_INFO, "[Main] Connection initiated, entering main loop");
            }
            else {
                LOG(LOG_ERROR, "[Main] Authentication failed");
                // 认证失败不阻塞：用本地自签会话继续连接（老客户端行为，token 直连房间服务器）
                LOG(LOG_WARN, "[Main] Falling back to local session and connecting directly...");
                LoginSession localSession = LoginAuth::LoginLocal(
                    Pair.DisplayName, Pair.UserID, client_data);
                if (localSession.valid()) {
                    g_client_instance->startUp(std::move(localSession), Params::ServerIP, Params::ServerPort);
                }
                else {
                    LOG(LOG_ERROR, "[Main] Local session failed too");
                    return 1;
                }
            }
			//return 0;
			WaitForever();
		}
		else {
            if (_nt_sdk_start) {
#ifdef Linker_NtUniSdk
                PythonEventEngine e;
                e.trigger("on_init_uni_sdk");
                Logger::getInstance().log_("InitUniSdk!!!!!!!!");
                MPayWrapper mw;
                mw.doLogin();
#else
#endif // DEBUG
            }
            if (_config_ctx_start_host_game) {
                // 宿主 `--do_main <name>`：reload / mod_reload / mcp_compile 三个入口
                // 已由 C++ 原生接管（真身对应物是 init.py 的 _on_reload / _do_mcp_compile），
                // 其余名字仍按原路径派发给 Python。
                // mcp_compile 需要立即结束进程：改用退出码回传 + 正常 return，
                // 让本函数作用域内的对象与静态对象都能析构（std::exit 会跳过它们）。
                int host_exit_code = -1;
                if (!HostMain::Dispatch(event_name, Params::params, &host_exit_code)) {
                    PythonEventEngine engine;
                    engine.trigger(event_name);
                }
                if (host_exit_code >= 0) {
                    return host_exit_code;
                }
            }
			//std::unique_ptr<WebSocketClient> wsc = std::make_unique<WebSocketClient>("45.253.177.72", 8899, "Minecraft-Bedrock", "/4034328500471339769/2881323365/1MYbM/W6znswDilR/8NBNA==/lqb546Yzvm5HL93jAL3BZw==");
			//wsc->connect();
			//分支逻辑，直接触发事件，供python调用，参数同host game事件
			PythonEventEngine engine;
			engine.trigger("on_event_name");
			WaitForever();
		}
	}
	else {
        /*
        PlayerAuthInput a;
        a.headRotation.x = 54.75494385f;
        a.headRotation.y = -94.53570557f;
        a.position.x = 54.47731781f;
        a.position.y = 99.62001038f;
        a.position.z = 18.59784508f;
        a.MoveVector.x = 0;
        a.MoveVector.y = 0;
        a.headYaw = -94.53570557f;
        //a.inputData.push_back((PlayerAuthInputData)0x18);
        //a.inputData.push_back((PlayerAuthInputData)0x31);
        a.inputData.push_back((PlayerAuthInputData)0x33);
        std::vector<uint8_t> s = a.Serializ();
        cout << Easy::StringToHex(std::string((char*)s.data(), s.size())) << '\n';
        */
        Params::logger = true;
        enableVTMode();
        Logger::getInstance().initialize();
        Logger::getInstance().log_("[Device Lost] The graphics context was gained", LOG_WARN);
        //LOG(LOG_WARN, "[Main] No arguments provided, running in standalone mode");
	}

    // 无参数且无配置文件 ⇒ 独立模式：记录一次日志后正常结束。
    // 这条 else 分支没有任何接管点，原先作为 `main` 落到函数尾是「隐式 return 0」；
    // 拆成 VectorMain 后该隐式规则不再适用（落到非 main 函数尾是 UB，MSVC 报 C4715）。
    // 显式返回 0 = 保持老 main 的退出码语义，不改变任何已有行为。
    return 0;
}