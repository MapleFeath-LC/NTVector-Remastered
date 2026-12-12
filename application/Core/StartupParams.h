#pragma once
#include <string>
#include <vector>
#include <atomic>

// 日志等级的类型（--logger[=all|error]）。同目录 quote include，零依赖纯逻辑层。
#include "LogLevelLogic.h"

class Params {
public:
    static std::string HostNethernetId;
    static std::string FromNethernetId;
	static std::vector<std::string> params;
	static std::string ServerIP;
	static int ServerPort;
	static std::string MD5Token;
    // 账号级身份（NetEase）：entity_id 由「本地 token 刷新」（OnlineReport，5min 一次）
    // 从 /authentication/update 的响应里取得，token 也由它刷新。
    // ⚠ 这两个值运行期会被上报线程改写：除了启动期（单线程、上报线程还没起来）
    //   可以直接读写 MD5Token，其它地方一律走下面两个加锁访问器，避免 std::string
    //   的跨线程读写竞争。
    static std::string AuthEntityId;
    static std::string GetToken();
    static void SetToken(const std::string& token);
    static std::string GetAuthEntityId();
    static void SetAuthEntityId(const std::string& entityId);
	static std::string DisplayName;
	static std::string UserID;
	// 本地联机（Tan Lobby）进房参数：由启动器（start.py）完成 HTTP 查房、
	// 传输服选择与 RakNet 密钥派生后，以 JSON 通过 --TanJoinInfo 传入。
	// C++ 只做 RakNet 登录/进房，再把信令参数交给 NetherNet。
	static std::string TanJoinInfo;
	// 仅导出 Python 接口清单（--dump-python-api）：初始化 Python 后写
	// python_api_dump.json 并直接退出，不登录、不进服。用于核对各模块注册函数。
	static bool DumpPythonApi;
	// 本地联机房主（--tan_host）建房参数：同一套派生数据 + 房间名/密码/人数 +
	// 转服目标，由启动器「建房」生成，经 --TanHostInfo / --TanHostInfoFile 传入。
	static std::string TanHostInfo;
	// 信令握手用的 seed/ticket（标准 Base64，16 字节）。由启动器按原始
	// token 算好后传入，C++ 不再保存原始 token。
	static std::string SignalingSeedB64;
	static std::string SignalingTicketB64;
	static std::string EngineVersion;
	static std::string PatchVersion;
	static std::string GameVersion;
	static std::string AuthServerUrl;
	static std::string NeteaseServerID;
    static std::string Expand;
    static std::string plugin_dir;   // VQ 秘密指定的插件藏匿目录（默认 ./scripts，--PluginDir 可覆盖）
    static bool g79;
	static bool disout;
	static bool logger;
    //
    //  ⚠ **唯一权威是 Params::logLevel**。别处不要再各自判「只输出错误」，
    //    一律由 Logger::getInstance().setLevel(Params::logLevel) 在解析收口处灌入。
    //  ⚠ 与 Params::logger 是**两个维度**：
    //      logger   = 是否输出（总开关；写 --logger 或 --logger=xxx 都会置 true）；
    //      logLevel = 输出哪些（All 全量 / ErrorOnly 只错误类别）。
    //    默认 All ⇒ 不加等级时与加等级之前的输出逐字节一致。
    static LogLevelLogic::Level logLevel;

    //
    //  ⚠ 与 logLevel 并列的**独立维度**：各处 Logger::initialize() 只重置类别
    //    true  = 打开 LOG_VERBOSE 类别（逐包/高频诊断日志，如 onSetActorData）。
    //    false = **默认**，整体静默（调用点因 LOG 宏短路而零开销）。
    //  ⚠ --verbose 隐含把 Params::logger 也置 true：否则「开了 verbose 却看不到
    //    任何日志」反直觉。单独 --logger[=all|error] **不**打开 VERBOSE。
    static bool logVerbose;

    // --text-trace（调试用，**默认关闭**）
    //   true  = Text 线格式诊断：收发原文 hex、判定出的 schema、未消费的尾部字节
    //           写入 text_wire.log（4 MiB 上限），并被断线原因一并记录。
    //   false = 默认。热路径上只多一次布尔判断：不拼 hex 字符串、不开文件、
    //           不进互斥量（bad_packet 类问题需要复现时才打开）。
    static bool textTrace;

    // --server-trace（调试用，**默认关闭**）
    //   开启 = 把服务端发来的每一个包（ID/大小/前 1KB 原文）异步写进
    //          server_packets.log（64 MiB 上限，独立写线程，不阻塞收包）。
    //          收到 Disconnect(5) 时追加一条带 reason 的尾注 —— 被踢后
    //          直接看断线前服务端下发了什么，不必依赖控制台历史。
    //   关闭 = 默认值。与 --text-trace / --dislog 一致：诊断类功能一律
    //          默认关闭，需要复现取证时才显式打开。
    static bool serverTrace;
    // 入站/出站记录是否**全量**（不按包号限流）。默认 false：
    // PyRpc(200)/MovePlayer(19) 这类周期性包每个只记前若干条，其余折成计数行，
    // 避免它们淹掉真正要看的断线现场、并按 MB/s 烧光文件额度。
    // --server-trace-full 打开即恢复逐条记录。
    static bool serverTraceFull;

	static bool script_mcp;
    // 周期性 PlayerAuthInput 心跳（A3）。**默认关闭**（保持既有行为）：
    // key_down / add_pot 只改本地状态，没有心跳就不会被序列化发出去 ——
    // 故 key_* 在心跳关闭时会打一条限频 WARN，提示插件调 enable_auth_input()。
    // --auto_auth_input 可开启。
    static bool AutoAuthInput;
    static bool RequestChunkRadius;
    // 接收热路径 ID=5 内核事件写 dis.log 的开关（默认关闭：
    // 同步写文件+flush 会拖慢接收线程；需要排查时加 --dislog 开启）
    static bool dislog;

    //
    //  ⚠ **唯一权威是 Params::impl**。别处不要再各自解读「走 C++ 还是走 Python」，
// （完整说明见 _comment_backup 同名文件）
    enum class ImplMode { Cpp, Python };
    static ImplMode impl;

    // 便捷判据。唯一权威 = impl。
    static bool UseCpp() { return impl == ImplMode::Cpp; }

    // 回调扩展开关（默认启用，--no-extra-callbacks 关闭全部以下改动：
    //   1. 恢复的 10 项 C++ 回调注册（Text/AddPlayer/PlayerList/DeathInfo/CommandOutput/MoveActorAbsolute/MoveActorDelta/TickSync/UpdatePlayerGameType/SetHealth/Respawn）
    //   2. onAddPlayer/onDeathInfo 新增的 Python 事件触发
    // ⚠ 本项现在**由 Params::impl 派生**：--impl=python 会连带关掉它；
    //   --no-extra-callbacks 只关它自己、不动 impl（保持旧语义：只退掉这 10 项注册）。
    static bool extra_callbacks;

    //  ⚠ 一律走 Python 侧**函数**热切换（tools.pos_sync / tools.pos_gravity），**不**开命令行参数：
    //    这两个行为是插件按场景选的，不是启动期定死的部署选项。

    // 只门控「服务端给了新位置之后**当场把位置推回服务端**」这两处：
    //   * onIDRespawn  state=1 ReadyToSpawn
    //   * onIDMovePlayer  mode==teleport
    // ⚠ 不门控的部分（它们是纯粹的 bug 修正，关掉只会退回有缺陷的行为）：
    //   * MovePlayer 的 runtime_id 线格式修正（zigzag -> 纯 LEB128）
    //   * LocalPlayer::position 与 NeoSetLocalPlayerPos 的双存储同步
    static bool pos_sync;

    // 落地状态「如实上报」开关。默认 **关**。
    // 打开后：出站 PlayerAuthInput.isOnGround / MovePlayer.OnGround 不再恒定写 true，
    // 而是回填服务端下发的真实 on_ground（由 onIDCorrectPlayerMovePrediction /
    // onIDMovePlayer 记录进 LocalPlayer::onGround），把「是否该受重力」交还服务端判定。
    // 关闭时保持历史行为（恒 true）——恒 true 等于每次都在告诉服务端"我站在地上"，
    // 服务端由此不会给机器人施加重力，这就是"机器人悬空不掉落"的成因。
    static bool pos_gravity;

    //  ⚠ 与 [pos] 域同款：没有命令行参数，一律由 Python 侧 tools.fly_* 热切换。

    // 飞行层总开关。默认 **关** ⇒ runLoopAuthInput 走与改造前逐字节一致的路径。
    // 打开后每个 50ms 心跳会按 tools.fly_* 设置的状态追加输入位 / MoveVector / 覆盖朝向。
    // 飞行层开关由 Python 线程写、由收包/心跳线程读，故用原子量；
    // 调用点的 bool 语义不变（atomic<bool> 可隐式转 bool）。
    static std::atomic<bool> fly_enabled;

    // 本模块是否**自己**把周期性 PlayerAuthInput 打开的（即启动时没带
    // --auto_auth_input）。只用于 fly_enable(False) 时把心跳恢复原状 ——
    // 若用户本来就开了 --auto_auth_input，就绝不替他关掉。
    static std::atomic<bool> fly_heartbeat_owned;

    // 起降手势里 `*_raw` 镜像位的编号口径。见 Packets/PlayerAuthInput.h 的枚举注释：
    //   0 = 关闭（默认）—— 只发两套表一致 (<45) 的位，最保守
    //   1 = 网易 / FFM / pre-transfer 口径（jump_released_raw=60 … sneak_current_raw=65）
    //   2 = 官方 1.21.120 JSON 口径（jump_released_raw=59 … sneak_current_raw=64）
    // 默认 0：位号分歧缺现场证据，宁可少发镜像位，也不静默改变输入语义。
    static int fly_raw_flags_mode;

	static long long PlayerEntityID;
    static int launcher_port;

    //  跨线程退出请求（S30）：任何线程只置标志（原子、非阻塞），由主线程 WaitForever()
    //  轮询到后在主线程这个安全点 std::exit。
    //  不能在网络/回调线程直接 exit(0)：exit 会跑 atexit 链、冲刷 iostream、析构静态对象，
    //  与持 peer 锁/GIL 的线程并发会卡死或崩溃，还会跳过接收循环里的 peer 回收。
    static std::atomic<bool> exitRequested;
    static std::atomic<int>  exitCode;
    static void RequestExit(int code) {
        exitCode.store(code, std::memory_order_relaxed);
        exitRequested.store(true, std::memory_order_release);
    }

    // --netcheck[=秒]：连上游戏服务端后，按此间隔把「本客户端 <-> 服务端」的链路
    // 检查报告（延迟/丢包/上下行速率/积压）写进日志。0 = 关闭（默认）。
    // 只读被动统计，不向对端发任何应用层探测包；Python 侧通用模块 tools 可随时取。
    static int netCheckIntervalSec;
};