#pragma once
#include <string>
// 目录名必须是全小写 slikenet：磁盘上实际目录是 Source/include/slikenet，
// Android/Termux 文件系统大小写敏感，写 SLikeNet 会 file not found。
#include <slikenet/BitStream.h>
#include <MessageIdentifiers.h>
#include <RakPeerInterface.h>
#include <RakNetTypes.h>
#include <RakSleep.h>

#include <iostream>
#include <future>
#include <memory>
#include <atomic>
#include <mutex>
#include "ECC.h"
#include "LinkStats.h"    // linkstats::Report：链路检查的数据结构与报告格式
#include "PacketBase.h"
#include "Logger.h"
#include "PacketCommon.h"
#include "PacketBuffer.h"
#include "SocketCallback.h"
#include "ZlibCompress.h"
#include "ZlibStreamCompressor.h"
#include "AES_GCM.h"
#include "Sha256Utils.h"
#include "LoginAuth.h"
#include "PythonWrapperCallback.h"
#include "PyEventHandler.h"

class ClientInstance;
class SocketCallback;     // invokeScriptCallback 的形参，在本头文件内只需前置声明
class ConnectInstance : public std::enable_shared_from_this<ConnectInstance>
{
public:
	using ReceiveCallback = std::function<void(ConnectInstance*, const std::vector<uint8_t>&)>;
	ConnectInstance(std::string chain, std::string skindata, std::string ip, int port, EVP_PKEY* ec_key, ClientInstance*);
    virtual ~ConnectInstance();                          // 是 virtual
    virtual void Connect();                              // 是 virtual
    virtual void Disconnect();                           // 是 virtual
    virtual int WritePacket(PacketBase& Packet);         // 是 virtual
virtual int WritePacket(const std::string& Packet);   // 不 virtual
    // 按 const 引用接收：原写法按值传参，调用点传左值时先整包深拷贝一次，
    // 函数内 appendDataWithTimeout 再拷一次。裸 vector 发包（SubChunk 区块数据等）
    // 每包几十 KB，这一次白拷在区块加载期是可见的。
    virtual int WritePacket(const std::vector<uint8_t>& Packet);// 是 virtual

    // 批量投递**已分帧**字节（每帧 = varint 长度前缀 + 完整包体），用于
    // engine.settingscommand_batch：整批只做一次加锁与一次 memcpy，不再是每条命令
    // 一次 Serializ 堆分配 + 一次独立加锁。commands = 本批包含的命令条数，
    // 仅用于逐条记账自动保活（ClientInstance::NoteCommandSent），必须与帧数一致。
    // 返回 0 = 整批已入队；-1 = 已断开 / 背压超时（一个字节都没写入，调用方应停止投递）。
    // 是 virtual：NetherNet 路径的「会话失效」标志是派生类私有的，必须由它自己先判。
    virtual int WriteFramedBatch(const uint8_t* framed, size_t size, uint32_t commands);

	void HandlePacket(unsigned char* data, size_t length);
    void RegisterReceiveCallBack(uint32_t id, ReceiveCallback callback);
    // priority（M16）：数值越大越先派发给该包 ID 的 Python 监听者，默认 0。
    // 契约来源 = ToolDelta/internal/packet_handler.py:79-85 的 add_dict_packet_listener(priority=0)。
    // 本工程**不实现**该契约的第三条「返回真值即阻断」（派发刻意异步，见 PythonWrapperCallback.h）。
    void RegisterReceiveCallBack(uint32_t id, PyObject* callback, bool, int priority = 0);
    // 结构化事件注册：语义与 RegisterReceiveCallBack(PyObject*) 相同，区别只在于载荷形态。
    // 实现显式给 PyEventHandler 传 structured=true，回调收到的是
    // BuildStructuredProtocolEvent 构造的结构化事件对象（对应 python 侧
    // register_structured_protocol_event），而不是原始 bytes。
    void RegisterStructuredReceiveCallBack(uint32_t id, PyObject* callback, bool is_kernel, int priority = 0);
    // 按回调对象注销活动连接上的 Python 协议监听器（热重载/卸载用）。
    void UnregisterReceiveCallBack(uint32_t id, PyObject* callback);
    void ClearUserEvent();
    void ClearKernelEvent();
    void ClearAllEvent();
    void setSessionKey(std::vector<uint8_t> key) { SESSING_KEY = std::move(key); }
    void setCompressionAlgorithm(std::unique_ptr<ZlibCompress> algo) {
        m_algorithm = std::move(algo);
    }

    // 瞬时延迟：登录、命令、攻击/交互、移动输入这类实时包不参与合批等待。
    void noteUrgentPacket(uint32_t id) {
        switch (id) {
        case 1:   case 4:   case 5:     // Login / Handshake / Disconnect
        case 30:  case 33:  case 36:    // InventoryTransaction / Interact / PlayerAction
        case 44:   case 69:             // Animate / RequestChunkRadius
        case 77:   case 113:            // CommandRequest / SetLocalPlayerAsInitialised
        case 143:  case 144:            // RequestNetworkSettings / PlayerAuthInput
            m_urgent_pending.store(true, std::memory_order_relaxed);
            break;
        default:
            break;
        }
    }
    bool consumeUrgent() {
        return m_urgent_pending.exchange(false, std::memory_order_relaxed);
    }
    // 压缩开关由接收线程写（NetworkSettings 回调）、发送线程读 ⇒ 用 release/acquire
    // 发布；同一次发布同时保证 m_algorithm 的构造对该读侧可见。
    void setNetworkSettingEnabled(bool enabled) {
        is_networksetting.store(enabled, std::memory_order_release);
    }
	std::string chain;
	std::string skindata;
	std::string ip;
	int port;
	EVP_PKEY* EC_KEY;
	//ZlibCompress* m_algorithm;
    // S30：由 startUp 所在线程写、由接收线程读，原来是无同步的裸 bool。
    std::atomic<bool> is_disconnect_exit{ false };

    // ---- 进服（spawn）序列进度位 ----
    // 进服收尾必须等**两件事都到齐**才做，口径同 PhoenixBuilder / flowers-for-machines 的
    // tryFinaliseClientConn（core/minecraft/conn.go:1392-1412）与 neomega-core 的同名函数
    // （minecraft_neo/login_and_spawn_core/react.go:786-796）：
    //     spawnStatusSeen  <- PlayStatus(3 PlayerSpawn)
    //     chunkRadiusSeen  <- ChunkRadiusUpdated
    // 任一条件早到就发收尾包，会让服务端在它自己还没结束加载时收到「客户端已初始化」。
    // 由接收线程写（HandlePacket 单线程派发），但状态查询/诊断可能从别的线程读，故用原子量。
    // 每次 startUp 都会新建 ConnectInstance，因此这里无需显式复位。
    std::atomic<bool> spawnStatusSeen{ false };
    std::atomic<bool> chunkRadiusSeen{ false };
    // 收尾包已发。用 exchange 抢占，保证重连过程中的重复派发不会把
    // ServerBoundLoadingScreen(end) + SetLocalPlayerAsInitialised 发第二遍。
    std::atomic<bool> spawnFinalised{ false };

	void AESInitialize(std::vector<unsigned char> key256);
    ClientInstance* getClientInstance() {
        // m_instance 是原子量：由 disconnect() 所在线程清空、由工作线程
        // （回调链上的 getClientInstance）读取。用它代替裸指针可保证工作线程
        // 不会读到撕裂值；返回 nullptr 时调用方已有判空（见 CallbackManager）。
        return m_instance.load(std::memory_order_acquire);
    }
    // 由 ~ClientInstance 调用：断开回指，使之后的包回调拿不到正在析构的客户端。
    // 必须在 delete ClientInstance 之前调用。
    void clearClientInstance() {
        m_instance.store(nullptr, std::memory_order_release);
    }
    // 暴露发送缓冲区的运行时指标，供 Python 侧 get_transfer_stats() 读取。
    // PacketBuffer::getStats() 早已实现但此前无任何调用点（死代码），
    // 这让"卡顿来自哪里"只能靠猜；现在可从插件侧实测队列深度与背压次数。
    PacketBuffer::BufferStats getSendBufferStats() const {
        return m_buffer.getStats();
    }
    // 发送缓冲里是否还有待发送字节（就绪队列 + 活动段）。
    // 用途 = 优雅离服（ClientInstance::quitGame）的第二段「等 flush」：
    // 发完 disconnect(5) 后轮询本函数，直到发送线程把整批取走或超时。
    // 走 m_buffer 的线程安全入口（hasData 内部加锁），可从任意线程调用。
    bool hasPendingSendData() const {
        return m_buffer.hasData();
    }
    // 优雅离服（ClientInstance::quitGame）的第二段「等 flush」的阻塞版：
    // 发送线程把整批取走（缓冲排空）即返回 true，超时/断开返回 false。
    // 替代旧的 2ms 轮询 hasPendingSendData：唤醒即返回，消除最坏 2ms 的
    // 尾部延迟，空转次数降为 0。语义不变（只保证「已取走」，不保证「已发出」）。
    template<typename Rep, typename Period>
    bool waitSendBufferEmpty(const std::chrono::duration<Rep, Period>& timeout) {
        return m_buffer.waitForEmpty(timeout);
    }
    // ---- 网络链路检查（本客户端 <-> 当前所连服务端）----
    // 取最近一次链路快照。快照由**接收线程每秒刷新**（它独占 peer），因此本方法
    // 既不触碰 SLikeNet 的无锁内部表、也不阻塞网络线程，可从任意线程调用
    //（Python 插件线程、命令行报告线程）。代价是快照最多陈旧约 1 秒 ——
    // 对「每秒滚动」的统计量来说本来就是同一个时间粒度。
    // 未连接时同样返回报告（state="not_connected"，本地队列与包计数仍然有效）。
    linkstats::Report getLinkReport() const;
    void setDisconnectExit() {
        is_disconnect_exit = true;
    }
    void markDisconnected();
    // RakNet 传输层报告连接终止时的统一处理，幂等（内部的 m_transport_lost
    // 交换保证只真正处理一次）。调用点有三类，不局限于接收线程：
    // 因此实现里触发的 Python 事件与四个 Store 的清理必须线程安全：它们此刻
// （完整说明见 _comment_backup 同名文件）
    void OnTransportLost(const char* reason);
protected:
    // 两者都由接收线程在握手/网络设置回调里写，由发送线程在每组数据前读。
    // 原子量 + release/acquire 发布，避免裸 bool 跨线程读写的 UB，并保证
    // 发布前构造好的 m_algorithm / SendKey / SESSING_KEY 对发送线程可见。
    std::atomic<bool> is_networksetting{ false };
    std::atomic<bool> is_servertoclient{ false };
    // 由持 GIL 的 Python 线程（disconnect）写、由两个 detach 的工作线程读。
    // 曾经是裸 bool：跨线程非同步读写（UB），且编译器有权把读值缓存在寄存器里，
    // 导致工作线程收不到退出信号而永久存活。
    std::atomic<bool> m_is_disconnect;
    // 是否有实时包在等待发送（发送线程据此跳过合批窗口）。
    std::atomic<bool> m_urgent_pending{ false };
    // Connect() 里调了 timeBeginPeriod(1) 提高定时器分辨率（配对释放见析构函数）。
    // 由 Connect() 所在线程写、由析构函数所在线程读，故用原子量。
    std::atomic<bool> m_timer_period_raised{ false };
    PacketBuffer m_buffer;
    std::unique_ptr<AesGcm> SendKey;
    std::unique_ptr<AesGcm> RecvKey;
    std::vector<uint8_t> SESSING_KEY;
    // 收发包计数：发送线程 ++、接收线程 / 诊断路径读 ⇒ 必须是原子量。
    // 曾经是裸 uint64_t + 读侧用 std::atomic_ref（C++20，libstdc++ 在
    // CMAKE_CXX_STANDARD 17 下不提供，Linux/Termux 直接编译失败）；
    // 改为 C++17 原生 std::atomic<uint64_t>，读写两侧语义不变。
    std::atomic<uint64_t> m_sendnum;
    std::unique_ptr<SocketCallback> m_callback;
    std::unique_ptr<PythonWrapperCallback> m_event_wrapper;
    std::unique_ptr<ZlibCompress> m_algorithm;

    // GCM 签名（SHA256）零拷贝版本：直接对「8 字节小端序号 + 载荷 + 会话密钥」三段做
    // 流式摘要，**不再**为求一次摘要把整段载荷复制进临时缓冲。结果写入 thread_local
    // （8 字节有效），返回指针；失败返回 nullptr。调用方须在同一栈帧内立即使用。
    // 收发两条路径共用（派生类 NetherNetConnectInstance 的发包线程也用它），故放在 protected。
    static const uint8_t* computeGcmSignInto(const uint8_t* payload, size_t len,
                                             const vector<uint8_t>& aeskey, uint64_t num);

    // 取本对象的 shared_ptr 并向下转型到实际（派生）类型：派生类里 shared_from_this()
    // 拿到的是 shared_ptr<ConnectInstance>，不便赋给派生类类型。
    // 安全性：调用时 this 的动态类型就是 T。
    template <typename T>
    std::shared_ptr<T> selfAs() { return std::static_pointer_cast<T>(shared_from_this()); }
private:
    void SendPacket();
    void ThreadHandle();
    // === 线程生命周期契约 ===
    // m_recv_thread / m_send_thread 为 detach，线程体各持一份 shared_from_this()，故本对象
    // 在最后一个工作线程退出前不会被析构（线程访问 buffer/callback/peer 均安全）。
    // 不用 join：析构方（engine.cpp 的 disconnect/delete）持 GIL，接收线程要经
    // PyEventHandler 取 GIL —— join 即 ABBA 死锁。
    // 推论：Disconnect() 必须让两个线程有限时间内主动退出（置 m_is_disconnect +
    // m_buffer.shutdown()），否则对象永不释放；peer 在析构里 delete，避免与循环中 Send() 互删。
    ConnectInstance* self() const { return const_cast<ConnectInstance*>(this); }
    // 同 m_sendnum：接收线程 ++、诊断路径读 ⇒ 原子量（C++17）。
    std::atomic<uint64_t> m_recvnum;

    // ---- 网络链路检查（见 Network/LinkStats.h）----
    // 真正去读 SLikeNet 统计的实现。**只允许在接收线程调用** —— peer 的
    // GetStatistics/GetLastPing 系列是无锁读，接收线程是唯一在收包路径上使用
    // peer 的线程；从别的线程读会与网络线程写竞争（读到半更新值），并且要遍历
    // remoteSystemList（关闭过程中可能已被释放）。
    linkstats::Report sampleLinkReport();
    // OnTransportLost 的幂等守卫：三个掉线分支 + 并发 Disconnect() 下只处理一次。
    std::atomic<bool> m_transport_lost{ false };
    mutable std::mutex m_linkMutex;
    linkstats::Report m_linkReport;              // 最近一次快照（接收线程每秒刷新）
    std::atomic<int64_t> m_connectedAtMs{ 0 };   // 连接建立时刻（steady_clock 毫秒；0 = 未建立）

	std::thread m_recv_thread;
	std::thread m_send_thread;
	SLNet::RakPeerInterface* peer;
	using PacketHandler = void(*)(const char* data, size_t len);
	// ID_CONNECTION_REQUEST_ACCEPTED 时写一次（ThreadHandle），而发送线程会读它
	//（SendPacket 判 UNASSIGNED + peer->Send 传参）⇒ 跨线程非同步读写（UB：
	// 可能读到撕裂的 address/port，把包发往错误地址或误判「地址未就绪」）。
	// 改为「锁保护的快照访问」：写侧 setAddress()、读侧 addressSnapshot()，
	// 全部走同一把 m_addressMutex。该量在连接建立后不再变化，锁恒无竞争，开销可忽略。
	SLNet::SystemAddress m_address;
	mutable std::mutex m_addressMutex;

	SLNet::SystemAddress addressSnapshot() const {
		std::lock_guard<std::mutex> lk(m_addressMutex);
		return m_address;
	}
	void setAddress(const SLNet::SystemAddress& addr) {
		std::lock_guard<std::mutex> lk(m_addressMutex);
		m_address = addr;
	}
    // 回指宿主 ClientInstance。由 Connect() 所在线程写，由工作线程读；
    // 析构前会被 clearClientInstance() 置空，因此工作线程拿到的一定是
    // 「尚未析构的客户端」或 nullptr。
    std::atomic<ClientInstance*> m_instance;
	// 0xFE 是 RakNet 未连接数据包的首字节标记。用 unsigned char 存放：
	// 0xFE 超出 signed char 范围，声明成 char 会触发 C4309（截断常量值）。
	static constexpr unsigned char header = 0xfe;
	// 允许 SocketCallback 调用 self()，仅用于「一次加锁查表 + 锁外执行」的合并查找路径。
	friend class SocketCallback;
};

