#include <Python.h>
#include <thread>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <new>          // std::nothrow
#include <string>
#include <vector>
// 目录名必须是全小写 slikenet（Android/Termux 文件系统大小写敏感）。
#include <slikenet/BitStream.h>
#include <MessageIdentifiers.h>
#include <RakPeerInterface.h>
#include <RakNetTypes.h>
#include <RakSleep.h>
#include "engine_wrapper.h"
#include "ErrorPython.h"   // ApiConnectionError：新版把 ConnectionError 也导出到 _raknet
#ifdef _WIN32
#include <windows.h>
#endif
#include "Logger.h"
#include "platform/PlatformThread.h"   // 跨平台线程优先级提升

#ifdef __cplusplus
extern "C" {
#endif

    // 前置声明
    extern PyTypeObject PyRakNet_Type;

    //  线程与对象的所有权模型
    //  接收线程是 detach 的（不能 join：事件工作线程会经 PythonEventEngine::trigger
    //  既然不能 join，就必须保证线程体**不依赖 PyRakNet 这个 PyObject**：
    //  否则对象被 GC（tp_dealloc）或解释器退出后，仍在跑的接收线程会解引用已释放内存。
// （完整说明见 _comment_backup 同名文件）
    struct ReceivedMessage {
        uint8_t messageId = 0;
        std::vector<uint8_t> payload;   // 去掉首字节消息 ID 之后的载荷
        std::string address;            // 来源地址（不含端口）
    };

    // 接收队列上限：超过即丢弃最旧的一条（与新版一致），避免无界增长。
    static constexpr size_t kMaxQueuedMessages = 4096;

    // 突发判定窗口：距上次成功取包小于此值即认为「同一批 datagram 还在到达中」，
    // 此时用 100us 自旋接续；超过则视为空闲，直接 sleep 1ms（省掉忙等）。
    // 与 Network/ConnectInstance.cpp 的 kBurstWindowMs 取同一值、同一理由：
    // 空闲期自旋只多买到约 0.04ms 的平均入站延迟，却要烧掉约 9% 的一个核。
    static constexpr int kBurstWindowMs = 5;

    // 事件派发任务：承载旧接收线程内联触发的全部事件。
    // kind：1=ID_CONNECTION_REQUEST_ACCEPTED(s1=地址)
    //       2=ID_DISCONNECTION_NOTIFICATION
    //       3=ID_CONNECTION_LOST
    //       4=ID_CONNECTION_ATTEMPT_FAILED
    //       5=on_raknet_message(s1=载荷(按旧口径转 str), s2=地址)
    // 所有事件的第一个实参恒为 instanceId。
    struct RakNetEventTask {
        int kind = 0;
        int instanceId = 0;
        std::string s1;
        std::string s2;
    };

    // 事件队列上限：超过即丢最旧一条，与收包队列同策略，避免无界增长。
    static constexpr size_t kMaxQueuedEvents = 8192;

    struct RakNetControl {
        SLNet::RakPeerInterface* peer = nullptr;
        // 远端地址由**接收线程**在连接事件里写、由 Python 线程（send / disconnect /
        // get_connection_state）读。裸 SystemAddress 是无同步读写（撕裂后可能把包发到
        // 错误地址），故所有访问都经下面两个加锁访问器。
        std::mutex addrMutex;
        SLNet::SystemAddress systemAddress = SLNet::UNASSIGNED_SYSTEM_ADDRESS;
        void setSystemAddress(const SLNet::SystemAddress& a) {
            std::lock_guard<std::mutex> lk(addrMutex);
            systemAddress = a;
        }
        SLNet::SystemAddress getSystemAddress() {
            std::lock_guard<std::mutex> lk(addrMutex);
            return systemAddress;
        }
        std::atomic<bool> running{false};
        std::atomic<int> refs{1};
        int instance_id = 0;

        // ---- Python 拉取式收包队列（新版 ReceivePacket / GetReceiveQueueSize 的支撑）----
        // 队列与同步原语都放在引用计数的控制块里：等待 ReceivePacket 的 Python 线程进入等待前
        // 先给自己加一份引用，因此 Shutdown/delete 释放控制块时，等待方仍能安全使用队列。
        std::mutex queueMutex;
        std::condition_variable queueCondition;
        std::deque<ReceivedMessage> receiveQueue;

        // ---- Python 事件派发队列（接收线程 -> 独立事件工作线程）----
        // 旧模型：接收线程内联调 PythonEventEngine::trigger（同步取 GIL + 跑 Python 回调）。
        // 慢回调/GIL 被占期间接收线程无法回到 peer->Receive()，而 Receive() 内部驱动
        // RakNet 的 Update()（回 ACK / 重传 / keepalive）—— 停顿数秒即被服务端判超时，
        // 收到 ID_CONNECTION_LOST。改为接收线程只入队，由独立事件线程取 GIL 派发，
        // RakNet 泵永不被 Python 侧阻塞。
        std::mutex eventMutex;
        std::condition_variable eventCondition;
        std::deque<struct RakNetEventTask> eventQueue;
        std::atomic<bool> eventWorkerRunning{false};

        // 归还一份引用；归零时由最后一位持有者销毁。
        static void release(RakNetControl* c) {
            if (!c) return;
            if (c->refs.fetch_sub(1) == 1) {
                c->running.store(false);
                if (c->peer) {
                    c->peer->Shutdown(300);
                    SLNet::RakPeerInterface::DestroyInstance(c->peer);
                    c->peer = nullptr;
                }
                delete c;
            }
        }
    };

    // RakNet 对象的 Python 封装结构
    typedef struct {
        PyObject_HEAD
            RakNetControl* ctrl;   // 线程与 peer 的共享控制块（唯一持有者在此或接收线程）
    } PyRakNet;

    static std::atomic<int> g_next_instance_id{1};

    // 把一条已收到的包放进拉取式队列（供 ReceivePacket / GetReceiveQueueSize 使用）。
    // 队列满时丢弃最旧的一条：宁可丢旧数据，也不让内存无界增长。
    static void raknet_queue_packet(RakNetControl* ctrl, const SLNet::Packet* packet) {
        if (!ctrl || !packet) return;
        ReceivedMessage message;
        if (packet->length > 0 && packet->data) {
            message.messageId = packet->data[0];
            if (packet->length > 1) {
                message.payload.assign(packet->data + 1, packet->data + packet->length);
            }
        }
        message.address = packet->systemAddress.ToString(false);

        {
            std::lock_guard<std::mutex> lock(ctrl->queueMutex);
            if (ctrl->receiveQueue.size() >= kMaxQueuedMessages) {
                ctrl->receiveQueue.pop_front();
            }
            ctrl->receiveQueue.emplace_back(std::move(message));
        }
        ctrl->queueCondition.notify_one();
    }

    // 把一个事件任务放进派发队列（接收线程调用，绝不阻塞在 GIL 上）。
    static void raknet_enqueue_event(RakNetControl* ctrl, RakNetEventTask task) {
        if (!ctrl) return;
        {
            std::lock_guard<std::mutex> lock(ctrl->eventMutex);
            if (ctrl->eventQueue.size() >= kMaxQueuedEvents) {
                ctrl->eventQueue.pop_front();
            }
            ctrl->eventQueue.emplace_back(std::move(task));
        }
        ctrl->eventCondition.notify_one();
    }

    // 事件工作线程：串行取 GIL 派发，慢 Python 回调只阻塞本线程。
    // 与接收线程同样只持控制块引用，退出条件 = eventWorkerRunning=false 且队列已排空。
    void raknet_event_thread_func_impl(RakNetControl* ctrl) {
        for (;;) {
            RakNetEventTask task;
            {
                std::unique_lock<std::mutex> lock(ctrl->eventMutex);
                ctrl->eventCondition.wait(lock, [&] {
                    return !ctrl->eventQueue.empty() || !ctrl->eventWorkerRunning.load();
                });
                if (ctrl->eventQueue.empty()) break;
                task = std::move(ctrl->eventQueue.front());
                ctrl->eventQueue.pop_front();
            }

            PythonEventEngine engine;
            switch (task.kind) {
            case 1:
                engine.trigger("ID_CONNECTION_REQUEST_ACCEPTED", task.instanceId, task.s1);
                break;
            case 2:
                engine.trigger("ID_DISCONNECTION_NOTIFICATION", task.instanceId);
                break;
            case 3:
                engine.trigger("ID_CONNECTION_LOST", task.instanceId);
                break;
            case 4:
                engine.trigger("ID_CONNECTION_ATTEMPT_FAILED", task.instanceId);
                break;
            case 5:
                // 与旧路径一致：std::string -> Python str（不是 bytes）
                engine.trigger("on_raknet_message", task.instanceId, task.s1, task.s2);
                break;
            default:
                break;
            }
        }
        RakNetControl::release(ctrl);
    }

    // 线程入口包装：本线程是 detach 的，异常一旦逃出线程函数就是 std::terminate
    // （进程直接消失、没有崩溃上下文），且 release(ctrl) 不会执行 ⇒ 控制块与 peer
    // 永久泄漏。engine.trigger 内部已吞掉 Python 回调异常，但 std::string 分配、
    // 日志写入等仍可能抛 bad_alloc，故整条线程体统一兜底。
    // 用 impl + 包装而非在体内套 try，是为了不打散原有缩进（diff 最小、便于回滚）。
    void raknet_event_thread_func(RakNetControl* ctrl) {
        try {
            raknet_event_thread_func_impl(ctrl);
        }
        catch (const std::exception& e) {
            Logger::getInstance().log(LOG_RAKNET,
                std::string("[RakNet] Event thread aborted by exception: ") + e.what());
            RakNetControl::release(ctrl);
        }
        catch (...) {
            Logger::getInstance().log(LOG_RAKNET,
                std::string("[RakNet] Event thread aborted by unknown exception"));
            RakNetControl::release(ctrl);
        }
    }

    // 接收线程函数。只捕获控制块，不触碰 PyObject。
    void raknet_recv_thread_func_impl(RakNetControl* ctrl) {
        // 原为 `#ifdef _WIN32 SetThreadPriority(..., ABOVE_NORMAL)`，现走 platform:: 抽象。
        platform::RaiseCurrentThreadPriority();
        Logger::getInstance().log(LOG_RAKNET, std::string() + "[RakNet] Recv thread started, instance_id: " + std::to_string(ctrl->instance_id));

        // 最近一次成功取到包的时刻：自旋只在突发期内做（理由见下方的等待分支）。
        // 初始化为「已空闲很久」，使首个包之前不做无谓自旋。
        auto lastPacketAt = std::chrono::steady_clock::now()
                          - std::chrono::milliseconds(kBurstWindowMs + 1);
        while (ctrl->running.load()) {
            if (!ctrl->peer) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                continue;
            }

            // 处理所有已到达的数据包
            SLNet::Packet* packet = ctrl->peer->Receive();
            while (ctrl->running.load() && packet) {
                lastPacketAt = std::chrono::steady_clock::now();
                // 长度防御：RakNet 系统包至少 1 字节，但长度来自网络栈，
                // 读 data[0] 前必须确认，避免越界读。
                if (packet->length == 0) {
                    ctrl->peer->DeallocatePacket(packet);
                    packet = ctrl->peer->Receive();
                    continue;
                }
                unsigned char messageId = packet->data[0];

                // 新版新增能力：把包同时推进拉取式队列（Python 侧 ReceivePacket 用）。
                // 事件触发路径不变，二者互不影响。
                raknet_queue_packet(ctrl, packet);

                switch (messageId) {
                case ID_CONNECTION_REQUEST_ACCEPTED:
                    Logger::getInstance().log_("ID_CONNECTION_REQUEST_ACCEPTED", LOG_NETWORK);
                    ctrl->setSystemAddress(packet->systemAddress);

                    Logger::getInstance().log(LOG_RAKNET, std::string() + "[RakNet] Connection accepted, instance_id: " + std::to_string(ctrl->instance_id) +
                        ", address: " + packet->systemAddress.ToString(false));

                    raknet_enqueue_event(ctrl,
                        RakNetEventTask{1, ctrl->instance_id, packet->systemAddress.ToString(false), std::string()});
                    break;

                case ID_DISCONNECTION_NOTIFICATION:
                    Logger::getInstance().log_("ID_DISCONNECTION_NOTIFICATION", LOG_NETWORK);
                    Logger::getInstance().log(LOG_RAKNET, std::string() + "[RakNet] Disconnected, instance_id: " + std::to_string(ctrl->instance_id));
                    raknet_enqueue_event(ctrl, RakNetEventTask{2, ctrl->instance_id, std::string(), std::string()});
                    ctrl->setSystemAddress(SLNet::UNASSIGNED_SYSTEM_ADDRESS);
                    break;

                case ID_CONNECTION_LOST:
                    Logger::getInstance().log_("ID_CONNECTION_LOST", LOG_NETWORK);
                    Logger::getInstance().log(LOG_RAKNET, std::string() + "[RakNet] Connection lost, instance_id: " + std::to_string(ctrl->instance_id));
                    raknet_enqueue_event(ctrl, RakNetEventTask{3, ctrl->instance_id, std::string(), std::string()});
                    ctrl->setSystemAddress(SLNet::UNASSIGNED_SYSTEM_ADDRESS);
                    break;

                case ID_CONNECTION_ATTEMPT_FAILED:
                    Logger::getInstance().log_("ID_CONNECTION_ATTEMPT_FAILED", LOG_NETWORK);
                    Logger::getInstance().log(LOG_RAKNET, std::string() + "[RakNet] Connection attempt failed, instance_id: " + std::to_string(ctrl->instance_id));
                    raknet_enqueue_event(ctrl, RakNetEventTask{4, ctrl->instance_id, std::string(), std::string()});
                    ctrl->setSystemAddress(SLNet::UNASSIGNED_SYSTEM_ADDRESS);
                    break;

                case 0xfe:  // 自定义协议数据包
                    Logger::getInstance().log(LOG_RAKNET, std::string() + "[RakNet] Message received, instance_id: " + std::to_string(ctrl->instance_id) +
                        ", length: " + std::to_string(packet->length - 1));
                    {
                        RakNetEventTask task;
                        task.kind = 5;
                        task.instanceId = ctrl->instance_id;
                        task.s1.assign((char*)packet->data + 1, packet->length - 1);
                        task.s2 = packet->systemAddress.ToString(false);
                        raknet_enqueue_event(ctrl, std::move(task));
                    }
                    break;

                default:
                    // 其余系统消息不记录日志，避免刷屏
                    break;
                }

                ctrl->peer->DeallocatePacket(packet);

                packet = ctrl->peer->Receive();
                if (!packet) {
                    // drain 间隙的自适应等待（与 Network/ConnectInstance.cpp 的接收循环同构）：
                    // SLikeNet 无事件式接收接口，固定 sleep 1ms 会给每个包平摊约 0.5~1ms、
                    // 最坏约 2ms 的入站延迟。但自旋**只在突发期内做** —— 空闲期自旋窗口
                    // 只覆盖约 9% 的时间，平均只多买到约 0.04ms 的入站延迟，却要烧掉
                    // 约 9% 的一个核（本核无就绪线程时 SwitchToThread/yield 立刻返回 = 忙等）。
                    // sleep 下限仍是 1ms：空闲期最坏入站延迟与改动前完全一致。
                    // 收包处理/顺序不变。
                    const auto now = std::chrono::steady_clock::now();
                    if (now - lastPacketAt < std::chrono::milliseconds(kBurstWindowMs)) {
                        const auto spinDeadline = now + std::chrono::microseconds(100);
                        do {
                            // SwitchToThread 为 Windows 专属；非 Windows（Android/Termux）
                            // 用 std::this_thread::yield()（sched_yield），语义同为让出一次。
#ifdef _WIN32
                            ::SwitchToThread();
#else
                            std::this_thread::yield();
#endif
                            packet = ctrl->peer->Receive();
                        } while (!packet && ctrl->running.load()
                                         && std::chrono::steady_clock::now() < spinDeadline);
                    }
                    if (!packet) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(1));
                    }
                }
            }
        }

        Logger::getInstance().log(LOG_RAKNET, std::string() + "[RakNet] Recv thread exited, instance_id: " + std::to_string(ctrl->instance_id));
        RakNetControl::release(ctrl);
    }

    // 线程入口包装（理由同 raknet_event_thread_func）：detach 线程里的异常必须
    // 在本函数内消化，否则 std::terminate 且 release(ctrl) 不执行 ⇒ 控制块泄漏。
    void raknet_recv_thread_func(RakNetControl* ctrl) {
        try {
            raknet_recv_thread_func_impl(ctrl);
        }
        catch (const std::exception& e) {
            Logger::getInstance().log(LOG_RAKNET,
                std::string("[RakNet] Recv thread aborted by exception: ") + e.what());
            RakNetControl::release(ctrl);
        }
        catch (...) {
            Logger::getInstance().log(LOG_RAKNET,
                std::string("[RakNet] Recv thread aborted by unknown exception"));
            RakNetControl::release(ctrl);
        }
    }

    //  资源释放（幂等）：停止接收线程并归还控制块引用。
    //  注意不 join 接收线程 —— 它会申请 GIL，join 即 ABBA 死锁；peer 的销毁
    //  由控制块的最后一份引用负责，因此这里放弃引用后线程仍可安全收尾。
    static void raknet_release(PyRakNet* self) {
        if (!self->ctrl) return;
        RakNetControl* ctrl = self->ctrl;
        self->ctrl = nullptr;      // 幂等：重复调用直接返回
        ctrl->running.store(false);
        // 唤醒可能正阻塞在 ReceivePacket 上的 Python 调用线程（其等待谓词含 running），
        // 否则它会一直等到超时才返回。
        ctrl->queueCondition.notify_all();
        // 停止事件工作线程：置位后唤醒，线程排空队列即退出（不 join，避免与 GIL 互锁）。
        ctrl->eventWorkerRunning.store(false);
        ctrl->eventCondition.notify_all();
        RakNetControl::release(ctrl);
    }

    // 真正的析构入口：CPython 以 tp_dealloc(obj) 单参调用。
    // 原实现把两参的模块方法强转成 destructor，第二参是栈上垃圾值，
    // 内部 PyArg_ParseTuple(garbage) 即野指针解引用 —— 每次对象被 GC 都会崩。
    static void raknet_dealloc(PyObject* self_obj) {
        raknet_release((PyRakNet*)self_obj);
        Py_TYPE(self_obj)->tp_free(self_obj);
    }

    // 模块方法 _raknet.delete(obj)：保留给显式释放的调用方，语义不变
    // （只释放底层资源，对象本身继续由 Python 引用计数管理）。
    static PyObject* raknet_delete(PyObject* self, PyObject* args) {
        PyObject* py_obj = NULL;
        if (!PyArg_ParseTuple(args, "O", &py_obj))
            return NULL;

        if (Py_TYPE(py_obj) != &PyRakNet_Type) {
            PyErr_SetString(PyExc_TypeError, "Expected RakNet object");
            return NULL;
        }

        raknet_release((PyRakNet*)py_obj);
        Py_RETURN_NONE;
    }

    // 获取 RakNet 实例
    static PyObject* raknet_get_raknet(PyObject* self, PyObject* args) {
        PyRakNet* raknet_obj = PyObject_New(PyRakNet, &PyRakNet_Type);
        if (!raknet_obj)
            return NULL;

        // PyObject_New 不保证零初始化，所有字段必须显式赋值
        raknet_obj->ctrl = new (std::nothrow) RakNetControl();
        if (!raknet_obj->ctrl) {
            Py_DECREF(raknet_obj);
            return PyErr_NoMemory();
        }
        raknet_obj->ctrl->peer = SLNet::RakPeerInterface::GetInstance();
        if (!raknet_obj->ctrl->peer) {
            delete raknet_obj->ctrl;
            raknet_obj->ctrl = nullptr;
            Py_DECREF(raknet_obj);
            PyErr_SetString(PyExc_RuntimeError, "Failed to create RakPeer instance");
            return NULL;
        }
        raknet_obj->ctrl->instance_id = g_next_instance_id.fetch_add(1);

        Logger::getInstance().log(LOG_RAKNET, std::string() + "[RakNet] Instance created, ID: " + std::to_string(raknet_obj->ctrl->instance_id));

        return (PyObject*)raknet_obj;
    }

    // Startup - 初始化
    static PyObject* raknet_startup(PyRakNet* self, PyObject* args) {
        unsigned short port = 0;
        int maxConnections = 1;

        if (!PyArg_ParseTuple(args, "|Hi", &port, &maxConnections))
            return NULL;

        if (!self->ctrl || !self->ctrl->peer) {
            PyErr_SetString(PyExc_RuntimeError, "RakPeer not initialized");
            return NULL;
        }
        if (maxConnections < 1) maxConnections = 1;

        SLNet::SocketDescriptor socketDescriptor(port, 0);
        SLNet::StartupResult result =
            self->ctrl->peer->Startup((unsigned short)maxConnections, &socketDescriptor, 1);

        if (result != SLNet::RAKNET_STARTED) {
            PyErr_Format(PyExc_RuntimeError, "Failed to startup RakNet (StartupResult=%d)", (int)result);
            return NULL;
        }

        self->ctrl->peer->SetMaximumIncomingConnections((unsigned short)maxConnections);

        // 启动接收线程。线程体只捕获控制块（自己持一份引用），
        // 因此即使本 PyObject 随后被 GC 也不会访问到已释放内存。
        if (!self->ctrl->running.exchange(true)) {
            RakNetControl* ctrl = self->ctrl;
            ctrl->refs.fetch_add(1);
            try {
                std::thread(raknet_recv_thread_func, ctrl).detach();
            }
            catch (...) {
                // 线程创建失败：归还刚加上的引用，并把运行标志复位，
                // 否则 ctrl 永远多出一份引用（peer 永不释放）。
                ctrl->running.store(false);
                RakNetControl::release(ctrl);
                PyErr_SetString(PyExc_RuntimeError, "Failed to start RakNet receive thread");
                return NULL;
            }
            Logger::getInstance().log(LOG_RAKNET, std::string() + "[RakNet] Recv thread started, instance_id: " + std::to_string(ctrl->instance_id));
        }

        // 启动事件工作线程（与接收线程同生命周期，失败不影响收包，只是事件不再派发）。
        if (!self->ctrl->eventWorkerRunning.exchange(true)) {
            RakNetControl* event_ctrl = self->ctrl;
            event_ctrl->refs.fetch_add(1);
            try {
                std::thread(raknet_event_thread_func, event_ctrl).detach();
            }
            catch (...) {
                event_ctrl->eventWorkerRunning.store(false);
                RakNetControl::release(event_ctrl);
                Logger::getInstance().log(LOG_WARN, "[RakNet] Failed to start event worker thread, events will not be dispatched");
            }
        }

        Py_RETURN_NONE;
    }

    // Connect - 连接服务器
    static PyObject* raknet_connect(PyRakNet* self, PyObject* args) {
        const char* host;
        unsigned short port;
        const char* password = NULL;
        Py_ssize_t passwordLen = 0;

        if (!PyArg_ParseTuple(args, "sH|y#", &host, &port, &password, &passwordLen))
            return NULL;

        if (!self->ctrl || !self->ctrl->peer) {
            PyErr_SetString(PyExc_RuntimeError, "RakPeer not initialized");
            return NULL;
        }

        // 连接前把超时放宽到 30 秒（默认 10 秒）：娱乐模式后台节流 / 短时网络抖动下，
        // 10 秒无流量即判 ID_CONNECTION_LOST，30 秒显著降低误断（与主连接同一教训）。
        self->ctrl->peer->SetTimeoutTime(30000, SLNet::UNASSIGNED_SYSTEM_ADDRESS);

        SLNet::ConnectionAttemptResult result;
        if (password && passwordLen > 0) {
            result = self->ctrl->peer->Connect(host, port, password, (int)passwordLen);
        }
        else {
            result = self->ctrl->peer->Connect(host, port, 0, 0);
        }

        if (result != SLNet::CONNECTION_ATTEMPT_STARTED) {
            PyErr_Format(PyExc_RuntimeError, "Failed to connect (result=%d)", (int)result);
            return NULL;
        }

        Logger::getInstance().log(LOG_RAKNET, std::string() + "[RakNet] Connecting to " + host + ":" + std::to_string(port) +
            ", instance_id: " + std::to_string(self->ctrl->instance_id));
        Py_RETURN_NONE;
    }

    // Send - 发送数据，自动加上 0xfe 头
    // priority / reliability / orderingChannel 为可选参数，默认 MEDIUM_PRIORITY + UNRELIABLE，
    // 与改动前的固定行为一致；显式传入时按调用方指定的值上路。
    // 取值范围与 SLikeNet 的枚举边界对齐（常量见文件末尾 PyInit__raknet 的导出）。
    static PyObject* raknet_send(PyRakNet* self, PyObject* args) {
        const char* data;
        Py_ssize_t length;
        int priority = MEDIUM_PRIORITY;
        int reliability = UNRELIABLE;
        int orderingChannel = 0;

        // orderingChannel 用 i 而非 b：与 PythonAPI/Stubs/_raknet.pyi 声明的 int 一致，
        // 且能配合下面的 0..31 范围校验给出明确报错（b 会在 PyArg_ParseTuple 阶段
        // 对 >127 的值直接抛 OverflowError，错误信息对调用方不友好）。
        if (!PyArg_ParseTuple(args, "y#|iii", &data, &length, &priority, &reliability, &orderingChannel))
            return NULL;

        if (!self->ctrl || !self->ctrl->peer) {
            PyErr_SetString(PyExc_RuntimeError, "RakPeer not initialized");
            return NULL;
        }

        const SLNet::SystemAddress target = self->ctrl->getSystemAddress();
        if (target == SLNet::UNASSIGNED_SYSTEM_ADDRESS) {
            PyErr_SetString(PyExc_RuntimeError, "Not connected to any server");
            return NULL;
        }

        // 范围校验：越界的枚举值强转后交给 SLikeNet 会产生未定义的路由/分片行为
        // （枚举本身只有 5 个优先级 / 8 个可靠性取值），因此在进入 Send 之前拦下。
        if (priority < 0 || priority >= NUMBER_OF_PRIORITIES) {
            PyErr_SetString(PyExc_ValueError, "priority is outside the PacketPriority range");
            return NULL;
        }
        if (reliability < 0 || reliability >= NUMBER_OF_RELIABILITIES) {
            PyErr_SetString(PyExc_ValueError, "reliability is outside the PacketReliability range");
            return NULL;
        }
        if (orderingChannel < 0 || orderingChannel > 31) {
            PyErr_SetString(PyExc_ValueError, "ordering_channel must be between 0 and 31");
            return NULL;
        }

        // 组帧缓冲：1 字节消息 ID(0xfe) + 载荷
        char* send_buffer = (char*)PyMem_Malloc((size_t)length + 1);
        if (!send_buffer) {
            PyErr_SetString(PyExc_MemoryError, "Failed to allocate send buffer");
            return NULL;
        }

        // 0xFE 是 RakNet 的「自定义包」消息 ID。MSVC 的 char 有符号，直接写
        // (char)0xfe 会触发 C4310（常量截断），这里显式走 unsigned char。
        const unsigned char kUserPacketId = 0xfe;
        send_buffer[0] = static_cast<char>(kUserPacketId);
        // 空载荷时 data 仍可能是指向长度 0 的合法指针，但 memcpy 的 src 不做空指针检查
        // （UB），显式跳过更稳妥。
        if (length > 0)
            memcpy(send_buffer + 1, data, (size_t)length);

        uint32_t result = self->ctrl->peer->Send(
            send_buffer,
            (uint32_t)(length + 1),
            (PacketPriority)priority,
            (PacketReliability)reliability,
            (char)orderingChannel,
            target,
            false
        );

        PyMem_Free(send_buffer);
        Logger::getInstance().log(LOG_RAKNET, std::string() + "[RakNet] Sent " + std::to_string(length) +
            " bytes, instance_id: " + std::to_string(self->ctrl->instance_id));
        return PyLong_FromLong(result);
    }

    // Receive - 兼容同步接口，返回状态字节
    static PyObject* raknet_receive(PyRakNet* self, PyObject* args) {
        int requestedLength;
        if (!PyArg_ParseTuple(args, "i", &requestedLength))
            return NULL;
        if (requestedLength < 0) {
            PyErr_SetString(PyExc_ValueError, "requestedLength must be >= 0");
            return NULL;
        }

        char* result = (char*)PyMem_Malloc((size_t)requestedLength + 1);
        if (!result) {
            PyErr_SetString(PyExc_MemoryError, "Failed to allocate memory");
            return NULL;
        }

        result[0] = 0;  // 状态 0：无数据（数据请走回调）
        memset(result + 1, 0, (size_t)requestedLength);

        PyObject* ret = PyBytes_FromStringAndSize(result, (Py_ssize_t)requestedLength + 1);
        PyMem_Free(result);

        return ret;
    }

    // Disconnect - 断开连接
    static PyObject* raknet_disconnect(PyRakNet* self, PyObject* args) {
        if (!self->ctrl || !self->ctrl->peer) {
            PyErr_SetString(PyExc_RuntimeError, "RakPeer not initialized");
            return NULL;
        }
        const SLNet::SystemAddress target = self->ctrl->getSystemAddress();
        if (target != SLNet::UNASSIGNED_SYSTEM_ADDRESS) {
            self->ctrl->peer->CloseConnection(target, true);
            self->ctrl->setSystemAddress(SLNet::UNASSIGNED_SYSTEM_ADDRESS);
        }
        Logger::getInstance().log(LOG_RAKNET, std::string() + "[RakNet] Disconnected, instance_id: " + std::to_string(self->ctrl->instance_id));

        Py_RETURN_NONE;
    }

    // Shutdown - 关闭 RakPeer（等价于显式释放底层资源）
    static PyObject* raknet_shutdown(PyRakNet* self, PyObject* args) {
        unsigned int blockDuration = 300;

        if (!PyArg_ParseTuple(args, "|I", &blockDuration))
            return NULL;

        if (!self->ctrl) {
            PyErr_SetString(PyExc_RuntimeError, "RakPeer not initialized");
            return NULL;
        }

        const int instance_id = self->ctrl->instance_id;
        raknet_release(self);
        Logger::getInstance().log(LOG_RAKNET, std::string() + "[RakNet] Shutdown, instance_id: " + std::to_string(instance_id));

        Py_RETURN_NONE;
    }

    // 获取实例 ID
    static PyObject* raknet_get_instance_id(PyRakNet* self, PyObject* args) {
        if (!self->ctrl) return PyLong_FromLong(0);
        return PyLong_FromLong(self->ctrl->instance_id);
    }

    // GetConnectionState - 新版新增：返回 SLikeNet 连接状态，未连接返回 IS_NOT_CONNECTED
    static PyObject* raknet_get_connection_state(PyRakNet* self, PyObject* args) {
        if (!self->ctrl || !self->ctrl->peer) {
            return PyLong_FromLong(SLNet::IS_NOT_CONNECTED);
        }
        const SLNet::SystemAddress target = self->ctrl->getSystemAddress();
        if (target == SLNet::UNASSIGNED_SYSTEM_ADDRESS) {
            return PyLong_FromLong(SLNet::IS_NOT_CONNECTED);
        }
        return PyLong_FromLong(self->ctrl->peer->GetConnectionState(target));
    }

    // GetReceiveQueueSize - 新版新增：拉取式队列中待取包数
    static PyObject* raknet_get_receive_queue_size(PyRakNet* self, PyObject* args) {
        if (!self->ctrl) return PyLong_FromSize_t(0);
        std::lock_guard<std::mutex> lock(self->ctrl->queueMutex);
        return PyLong_FromSize_t(self->ctrl->receiveQueue.size());
    }

    // ReceivePacket - 新版新增：从拉取式队列取一条包，返回 dict 或 None。
    // dict 键：message_id / payload / address。timeout_ms 可选（默认 0 = 非阻塞）。
    static PyObject* raknet_receive_packet(PyRakNet* self, PyObject* args) {
        int timeoutMs = 0;
        if (!PyArg_ParseTuple(args, "|i", &timeoutMs))
            return NULL;
        if (timeoutMs < 0) {
            PyErr_SetString(PyExc_ValueError, "timeout_ms must not be negative");
            return NULL;
        }

        RakNetControl* ctrl = self->ctrl;
        if (!ctrl) Py_RETURN_NONE;

        // 持一份引用再释放 GIL 等待：Shutdown/delete 并发释放控制块时，
        // 等待期间本函数仍能安全访问 ctrl 上的队列。
        ctrl->refs.fetch_add(1);

        ReceivedMessage message;
        bool received = false;
        Py_BEGIN_ALLOW_THREADS
        {
            std::unique_lock<std::mutex> lock(ctrl->queueMutex);
            if (ctrl->receiveQueue.empty() && timeoutMs > 0) {
                ctrl->queueCondition.wait_for(lock, std::chrono::milliseconds(timeoutMs),
                    [&] { return !ctrl->receiveQueue.empty() || !ctrl->running.load(); });
            }
            if (!ctrl->receiveQueue.empty()) {
                message = std::move(ctrl->receiveQueue.front());
                ctrl->receiveQueue.pop_front();
                received = true;
            }
        }
        Py_END_ALLOW_THREADS

        RakNetControl::release(ctrl);   // 归还临时引用（可能销毁控制块）

        if (!received) Py_RETURN_NONE;

        PyObject* result = PyDict_New();
        if (!result) return NULL;
        PyObject* value = PyLong_FromUnsignedLong(message.messageId);
        if (value) { PyDict_SetItemString(result, "message_id", value); Py_DECREF(value); }
        value = PyBytes_FromStringAndSize(
            reinterpret_cast<const char*>(message.payload.data()), (Py_ssize_t)message.payload.size());
        if (value) { PyDict_SetItemString(result, "payload", value); Py_DECREF(value); }
        value = PyUnicode_FromStringAndSize(message.address.data(), (Py_ssize_t)message.address.size());
        if (value) { PyDict_SetItemString(result, "address", value); Py_DECREF(value); }
        return result;
    }

    // 方法表
    static PyMethodDef PyRakNet_methods[] = {
        {"Startup", (PyCFunction)raknet_startup, METH_VARARGS, "Startup RakNet"},
        {"Connect", (PyCFunction)raknet_connect, METH_VARARGS, "Connect to server"},
        {"Send", (PyCFunction)raknet_send, METH_VARARGS, "Send data with 0xfe header"},
        {"Receive", (PyCFunction)raknet_receive, METH_VARARGS, "Receive data (sync, use callbacks instead)"},
        {"ReceivePacket", (PyCFunction)raknet_receive_packet, METH_VARARGS, "Receive a packet dict or None"},
        {"Disconnect", (PyCFunction)raknet_disconnect, METH_VARARGS, "Disconnect"},
        {"Shutdown", (PyCFunction)raknet_shutdown, METH_VARARGS, "Shutdown"},
        {"GetInstanceId", (PyCFunction)raknet_get_instance_id, METH_NOARGS, "Get instance ID"},
        {"GetConnectionState", (PyCFunction)raknet_get_connection_state, METH_NOARGS, "Get SLikeNet connection state"},
        {"GetReceiveQueueSize", (PyCFunction)raknet_get_receive_queue_size, METH_NOARGS, "Get queued packet count"},
        {NULL, NULL, 0, NULL}
    };

    // PyTypeObject (Python 3) - fields assigned in PyInit__raknet
    PyTypeObject PyRakNet_Type = { PyVarObject_HEAD_INIT(NULL, 0) };

    // 模块方法
    static PyMethodDef RakNetMethods[] = {
        {"get_raknet", raknet_get_raknet, METH_VARARGS, "Create RakNet instance"},
        {"delete", raknet_delete, METH_VARARGS, "Delete RakNet instance"},
        {NULL, NULL, 0, NULL}
    };

    // Module init (Python 3)
    static struct PyModuleDef _raknet_module = { PyModuleDef_HEAD_INIT, "_raknet", NULL, -1, RakNetMethods };
    PyMODINIT_FUNC PyInit__raknet(void) {
        PyRakNet_Type.tp_name = "_raknet.RakNet";
        PyRakNet_Type.tp_basicsize = sizeof(PyRakNet);
        PyRakNet_Type.tp_flags = Py_TPFLAGS_DEFAULT;
        PyRakNet_Type.tp_doc = "RakNet wrapper object";
        PyRakNet_Type.tp_methods = PyRakNet_methods;
        PyRakNet_Type.tp_new = PyType_GenericNew;
        // 必须指向**单参** dealloc：destructor 原型是 void(PyObject*)，
        // 把两参的模块方法强转过来会导致第二参为垃圾值。
        PyRakNet_Type.tp_dealloc = (destructor)raknet_dealloc;
        if (PyType_Ready(&PyRakNet_Type) < 0)
            return NULL;

        PyObject* module = PyModule_Create(&_raknet_module);
        if (!module)
            return NULL;

        Py_INCREF(&PyRakNet_Type);
        PyModule_AddObject(module, "RakNet", (PyObject*)&PyRakNet_Type);

        // 新版新增：把 RakNet 的优先级/可靠性枚举导出到 Python 侧，供 Send 的可选参数使用。
        // 这些常量来自 SLikeNet 的 PacketPriority.h（经 RakPeerInterface.h 传递包含），
        // 未引入新的编译依赖。
        PyModule_AddIntConstant(module, "IMMEDIATE_PRIORITY", IMMEDIATE_PRIORITY);
        PyModule_AddIntConstant(module, "HIGH_PRIORITY", HIGH_PRIORITY);
        PyModule_AddIntConstant(module, "MEDIUM_PRIORITY", MEDIUM_PRIORITY);
        PyModule_AddIntConstant(module, "LOW_PRIORITY", LOW_PRIORITY);
        PyModule_AddIntConstant(module, "NUMBER_OF_PRIORITIES", NUMBER_OF_PRIORITIES);
        PyModule_AddIntConstant(module, "UNRELIABLE", UNRELIABLE);
        PyModule_AddIntConstant(module, "UNRELIABLE_SEQUENCED", UNRELIABLE_SEQUENCED);
        PyModule_AddIntConstant(module, "RELIABLE", RELIABLE);
        PyModule_AddIntConstant(module, "RELIABLE_ORDERED", RELIABLE_ORDERED);
        PyModule_AddIntConstant(module, "RELIABLE_SEQUENCED", RELIABLE_SEQUENCED);
        PyModule_AddIntConstant(module, "NUMBER_OF_RELIABILITIES", NUMBER_OF_RELIABILITIES);
        // 新版把共享的 ConnectionError 也挂到 _raknet 上（PyInit_api_errors 先于本模块执行，
        // 因此 ApiConnectionError 此时必非空）。
        Py_INCREF(ApiConnectionError);
        PyModule_AddObject(module, "ConnectionError", ApiConnectionError);

        Logger::getInstance().log(LOG_RAKNET, "[RakNet] Module initialized");
        return module;
    }

#ifdef __cplusplus
}
#endif
