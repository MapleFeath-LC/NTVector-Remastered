#pragma once

#include "BinaryWriter.h"
#include "PlayerAuthInput.h"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <mutex>
#include <vector>

// 心跳时基（唯一来源）。
//   * kTickMs      = ClientInstance::BaseTick 的周期（20 TPS 心跳）
//   * kOneShotTicks= 一次性按键（fly_jump / engine.key_press）保持的 tick 数
// Python 侧用 engine.get_tick_ms() / engine.get_one_shot_ticks() 读同一份常量，
// 避免宿主改了时基、插件还硬编码 200ms 而静默漂移。
namespace TickTiming {
constexpr int kTickMs = 50;        // 4 × 50ms = 200ms
constexpr int kOneShotTicks = 4;
}  // namespace TickTiming

// 其 bot-apk/fly.go 用「50ms 心跳 PlayerAuthInput + 输入位 + MoveVector」驱动移动）。
//
// ⚠ 本层默认**不生效**：总开关是 Params::fly_enabled（默认 false），由
// ⚠ 位号只用 ≤44 的输入位：官方 1.21.120 表与网易/FFM 表在 45 起分歧（详见
// （完整说明见 _comment_backup 同名文件）
struct FlyState {
    bool requested = false;      // 是否请求飞行（心跳持续追加 START_FLYING(42)）
    bool holdJump = false;       // 跳跃/上升键按住（飞行时=上升，地面时=跳跃）
    bool holdSneak = false;      // 潜行/下降键按住（飞行时=下降，地面时=潜行）
    int  jumpReleaseTicks = 0;   // >0：每 tick 递减，归零时自动松开 holdJump
    int  sneakReleaseTicks = 0;  // 同上，对应 holdSneak
    bool sneakReleaseEdge = false;   // holdSneak 由真变假的那一帧置位，消费一次后清
    unsigned int moveFlags = 0;  // 方向位掩码（位号 = PlayerAuthInputData 的枚举值）
    Vec2 moveVec{};              // MoveVector（X=左右，Y=前后；+Y 表示向前）
    // "双击跳"起降手势：0=无；1/2/3 = 正在发第几步；waitTicks = 本步还要维持几个 tick
    int  gestureStep = 0;
    int  gestureFlyFlag = 0;     // START_FLYING(42) 或 STOP_FLYING(43)
    int  gestureWaitTicks = 0;
    // 平滑旋转：在 tick 消费者里按 50ms 插值（不新开线程），t 从 1/steps 走到 1
    bool  rotateActive = false;
    float rotFromPitch = 0, rotFromYaw = 0;
    float rotDeltaPitch = 0, rotDeltaYaw = 0;
    float rotPitch = 0, rotYaw = 0;   // 本帧角度（插值结果）
    int   rotStep = 0, rotTotalSteps = 1;
};

// 新版快照 API 的返回结构（PythonAPI/GameStatePython.cpp 依赖）。
// 一次加锁拷出全部状态，调用方拿到的是自洽快照。
struct LocalPlayerSnapshot {
    bool available = false;
    bool positionAvailable = false;
    bool rotationAvailable = false;
    int64_t entityRuntimeID = 0;
    Vec2 headRotation{};
    Vec3 position{};
    Vec2 moveVector{};
    float headYaw = 0;
    std::vector<PlayerAuthInputData> inputData;
    bool readyPosDeltaDirty = false;
    // 出站 PlayerAuthInput.isOnGround / MovePlayer.OnGround 直接回填这个值。
    bool onGround = true;
};

class LocalPlayer
{
public:
    // 不要用 memset(this, 0, ...) 清零：本类含非平凡成员 std::vector inputData 与 std::mutex，
    // memset 会抹掉其已构造好的内部状态（形式上是未定义行为，仅在 MSVC 当前实现上碰巧可用）。
    // 改用类内初始化器，标量字段显式置 0、Vec2/Vec3 的类内初始化器自身置 0、
    // vector 正常默认构造，最终内存语义与原来的“全零 + 空 vector”完全一致。
    LocalPlayer() = default;

    //  公开字段（必须保留：Core/CallbackManager.cpp、Python/engine.cpp、
    //  Python/py_prism_game.cpp、Core/ClientInstance.h 都在直接读写）
    //  字段语义保持原样；下面新版 API 与它们共用同一份存储，不另存副本。
    __int64 EntityRuntimeID = 0;
    Vec2 headRotation{};   // Pitch 和 Yaw 表示玩家报告的旋转角度
    Vec3 position{};       // 玩家报告的位置
    Vec2 MoveVector{};     // 表示玩家报告的移动向量，通常是一个二维向量，表示玩家在水平面上的移动方向和速度（动量）
    float headYaw = 0;     // 表示玩家报告的头部水平旋转角度
    std::vector<PlayerAuthInputData> inputData;   // 表示玩家的输入数据，通常是一个包含多个 PlayerAuthInputData 枚举值的列表，表示玩家当前的输入状态
    bool readyPosDeltaDirty = false;              // 是否衰落伤害，false是有伤害

    // 来源两处（都在我方回填出站 on_ground 时被消费）：
    //   * MovePlayer                          —— 服务端把本地玩家坐标推下来时，每个 tick 一条（更频繁）
    //   * CorrectPlayerMovePrediction         —— 服务端纠正我方预测位置时
    // 默认 true = 与历史行为一致（改造前出站 on_ground 恒写 true）。只有服务端**明确**
    // 说「你在空中」时才会变 false —— 这样即使服务端从不纠正，也不会凭空把机器人扔下去。
    bool onGround = true;

    //  新版快照 API
    void Reset() {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_available = false;
        m_positionAvailable = false;
        m_positionTouched = false;
        m_rotationAvailable = false;
        EntityRuntimeID = 0;
        headRotation = {};
        position = {};
        MoveVector = {};
        headYaw = 0;
        inputData.clear();
        readyPosDeltaDirty = false;
        onGround = true;
        m_fly = FlyState{};   // 飞行/移动输入层一并归零（第 60 轮）
    }

    void SetServerState(int64_t runtimeID, const Vec3& value, float pitch = 0, float yaw = 0) {
        std::lock_guard<std::mutex> lock(m_mutex);
        EntityRuntimeID = runtimeID;
        position = value;
        headRotation = Vec2{ pitch, yaw };
        headYaw = yaw;
        m_available = true;
        m_positionAvailable = true;
        m_positionTouched = true;
        m_rotationAvailable = true;
    }

    // 取一份加锁快照。三个 *Available 标志是唯一判据：
    // CallbackManager 走的 Direct 入口会同步维护标志（见下方说明），
    // 不再需要「只要运行时 ID 已知就假定一切可用」的兼容推算。
    LocalPlayerSnapshot GetSnapshot() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        LocalPlayerSnapshot s;
        s.entityRuntimeID = EntityRuntimeID;
        s.headRotation = headRotation;
        s.position = position;
        s.moveVector = MoveVector;
        s.headYaw = headYaw;
        s.inputData = inputData;
        s.readyPosDeltaDirty = readyPosDeltaDirty;
        s.onGround = onGround;
        s.available = m_available;
        s.positionAvailable = m_positionAvailable;
        s.rotationAvailable = m_rotationAvailable;
        return s;
    }

    void SetPosition(const Vec3& value, bool serverConfirmed = true) {
        std::lock_guard<std::mutex> lock(m_mutex);
        position = value;
        m_positionAvailable = serverConfirmed;
        m_positionTouched = true;
    }

    // 形参原名 headYaw 与成员同名（/W4 C4458）。虽然 `this->` 已经消歧，但改名后
    // 「写的是成员」一眼可见，不必再靠 this-> 提示。
    void SetRotation(float pitch, float yaw, float headYawV, bool serverConfirmed = true) {
        std::lock_guard<std::mutex> lock(m_mutex);
        headRotation = Vec2{ pitch, yaw };
        headYaw = headYawV;
        m_rotationAvailable = serverConfirmed;
    }

    void AddPosition(float x, float y, float z) {
        std::lock_guard<std::mutex> lock(m_mutex);
        position.x += x;
        position.y += y;
        position.z += z;
        m_positionAvailable = false;
        m_positionTouched = true;
    }

    void AddHeadRotation(float pitch, float yaw) {
        std::lock_guard<std::mutex> lock(m_mutex);
        headRotation.x += pitch;
        headRotation.y += yaw;
        headYaw += yaw;
        m_rotationAvailable = false;
    }

    void AddInput(PlayerAuthInputData value) {
        std::lock_guard<std::mutex> lock(m_mutex);
        inputData.push_back(value);
    }

    void RemoveInput(PlayerAuthInputData value) {
        std::lock_guard<std::mutex> lock(m_mutex);
        inputData.erase(std::remove(inputData.begin(), inputData.end(), value), inputData.end());
    }

    //  直写字段的加锁等价物（供 CallbackManager.cpp 的收包回调使用）。
    //  与旧的裸字段赋值语义一致，同时维护三个 *Available 标志：
    //  StartGame 的 SetPosition/SetEntityRuntimeID 正是「服务端状态已知」的时刻，
    //  由入口直接置位后，GetSnapshot 不必再靠「运行时 ID != 0」反推。
    void SetEntityRuntimeIDDirect(int64_t id) {
        std::lock_guard<std::mutex> lock(m_mutex);
        EntityRuntimeID = id;
        m_available = (id != 0);
    }
    void SetPositionDirect(const Vec3& value) {
        std::lock_guard<std::mutex> lock(m_mutex);
        position = value;
        m_positionAvailable = true;
        m_positionTouched = true;
    }
    void SetOnGroundDirect(bool value) {
        std::lock_guard<std::mutex> lock(m_mutex);
        onGround = value;
    }
    // S48：出站心跳的读侧入口。原实现直接裸读 lp->onGround / readyPosDeltaDirty，
    // 而写侧来自收包线程（onIDMovePlayer、Respawn）与 Python 线程 —— 无同步读写是
    // 数据竞争。读侧统一走下面两个带锁入口。
    bool GetOnGroundDirect() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return onGround;
    }
    // 「读取并清除」合并成一次加锁：两步裸访问会让并发的 SetReadyPosDeltaDirtyDirect(true)
    // 在两步之间插进来，标记被我们清掉 ⇒ 那一次 resetPosition 丢失。
    bool ConsumeReadyPosDeltaDirty() {
        std::lock_guard<std::mutex> lock(m_mutex);
        const bool v = readyPosDeltaDirty;
        readyPosDeltaDirty = false;
        return v;
    }
    void SetReadyPosDeltaDirtyDirect(bool value) {
        std::lock_guard<std::mutex> lock(m_mutex);
        readyPosDeltaDirty = value;
    }
    // 背景：写侧是 Python 线程（py_prism_game.cpp 的 prism.rotate / prism.stop_move），
    // 读侧是 BaseTick 线程（CallbackManager::runLoopAuthInput 组装每 tick 心跳），
    // 原先两边都裸读写同一批 float 成员 ⇒ 形式上是数据竞争 UB。
    // 写入改到 m_mutex 之内；姿态被明确设置后同样置 rotationAvailable。
    void SetHeadRotationDirect(float pitch, float yaw, float headYawV) {
        std::lock_guard<std::mutex> lock(m_mutex);
        headRotation = Vec2{ pitch, yaw };
        headYaw = headYawV;
        m_rotationAvailable = true;
    }
    void SetMoveVectorDirect(const Vec2& v) {
        std::lock_guard<std::mutex> lock(m_mutex);
        MoveVector = v;
    }
    // 单次加锁取「出站心跳需要的姿态」，避免逐字段裸读。
    void GetPoseDirect(Vec2& outHeadRotation, Vec3& outPosition, float& outHeadYaw) const {
        std::lock_guard<std::mutex> lock(m_mutex);
        outHeadRotation = headRotation;
        outPosition     = position;
        outHeadYaw      = headYaw;
    }
    int64_t GetEntityRuntimeIDDirect() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return EntityRuntimeID;
    }
    Vec3 GetPositionDirect() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return position;
    }
    // 坐标是否已被服务端确认（SetPositionDirect 置真，Reset / 相对移动置假）。
    bool IsPositionAvailableDirect() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_positionAvailable;
    }
    // 本会话内坐标是否被**任何一方**写过（服务端确认、插件 set_pot/add_pot 都算）。
    // Reset() 清零。心跳闸门用它区分两种「未确认」：
    //   * 从未写过 = Reset 之后还没收到 StartGame ⇒ position 是 (0,0,0)，绝不能上报；
    //   * 写过但未对账 = 插件本地预测（set_pot/add_pot）⇒ 必须上报，否则心跳被暂停。
    bool HasPositionEverSetDirect() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_positionTouched;
    }

    //  inputData 的线程安全访问（我方原有入口，名字与新版 AddInput/RemoveInput 并存）
    // inputData 会被两个线程同时触碰：
    //   * 网络接收线程：收到迁移/预测校正包时 push_back 一个标记（如 MovePlayer 的 37）
    //   * tick 线程（runLoopAuthInput / prism_stop_move）：整表拷贝、erase / remove_if 清除
    // 直接并发读写 std::vector 是数据竞争：push_back 可能触发重新分配，让读方手里的
    // 迭代器/数据指针立刻失效（use-after-free），轻则丢标记，重则崩溃。
    // 所有访问统一走下面这几个带锁的入口；不要直接碰 inputData 成员。
    void addInput(PlayerAuthInputData v) {
        std::lock_guard<std::mutex> lk(m_mutex);
        inputData.push_back(v);
    }
    // 整组置位 / 清位（B1）：key_down(['jumping','jump_down']) 这类一次置多位的调用
    // 必须在一把锁内完成 —— 逐条调用时 20 TPS 心跳可能插进来，把「半组位」发出去
    // （例如只有 JUMPING 没有 JUMP_DOWN，服务端不会产生真实跳跃）。
    void addInputs(const std::vector<PlayerAuthInputData>& values) {
        std::lock_guard<std::mutex> lk(m_mutex);
        for (const PlayerAuthInputData v : values) {
            if (std::find(inputData.begin(), inputData.end(), v) == inputData.end())
                inputData.push_back(v);
        }
    }
    void removeInputs(const std::vector<PlayerAuthInputData>& values) {
        std::lock_guard<std::mutex> lk(m_mutex);
        for (const PlayerAuthInputData v : values)
            inputData.erase(std::remove(inputData.begin(), inputData.end(), v), inputData.end());
    }
    std::vector<PlayerAuthInputData> snapshotInput() {
        std::lock_guard<std::mutex> lk(m_mutex);
        return inputData;
    }
    void removeInput(PlayerAuthInputData v) {
        std::lock_guard<std::mutex> lk(m_mutex);
        inputData.erase(std::remove(inputData.begin(), inputData.end(), v), inputData.end());
    }
    // 「快照 + 移除某个值」的**合并入口**（本轮性能优化）。
    // 动机：runLoopAuthInput 每 tick 都要先 snapshotInput() 再 removeInput(HANDLED_TELEPORT)，
    // 两次各自加锁；合并成一次后仍是「先取快照、再 erase」的同一顺序，语义不变。
    // 返回值语义与 snapshotInput() 完全一致（拷贝而非引用）。
    std::vector<PlayerAuthInputData> snapshotInputAndRemove(PlayerAuthInputData v) {
        std::lock_guard<std::mutex> lk(m_mutex);
        std::vector<PlayerAuthInputData> snap = inputData;
        inputData.erase(std::remove(inputData.begin(), inputData.end(), v), inputData.end());
        return snap;
    }
    template <typename Pred>
    void removeInputIf(Pred pred) {
        std::lock_guard<std::mutex> lk(m_mutex);
        inputData.erase(std::remove_if(inputData.begin(), inputData.end(), pred), inputData.end());
    }
    void clearInput() {
        std::lock_guard<std::mutex> lk(m_mutex);
        inputData.clear();
    }

    //  写入口只有本段几个函数（Python 线程），读+推进只有 FlyTickAdvance（tick 线程），
    //  两者共用 m_mutex。除 FlyTickAdvance 外全部不返回值，调用方读状态一律走 FlySnapshot。

    // 俯仰角限制在 [-90, 90]（玩家视角物理范围）。
    static float FlyClampPitch(float p) {
        return p > 90.0f ? 90.0f : (p < -90.0f ? -90.0f : p);
    }
    // 角度归一到 [-180, 180)：平滑旋转走最短路径，避免 350°->10° 时倒退 340°。
    static float FlyNormalizeAngle(float a) {
        a = std::fmod(a, 360.0f);
        if (a < 0.0f) a += 360.0f;
        if (a > 180.0f) a -= 360.0f;
        return a;
    }

    // 是否请求飞行。true = 后续每个心跳都带 START_FLYING(42)，
    // 防止服务端因 UpdateAbilities 覆盖而取消飞行态。
    void FlySetRequested(bool requested) {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_fly.requested = requested;
    }

    // 起降「双击跳」手势的第一步（详见 Packets/PlayerAuthInput.h 与报告说明）。
    // flyFlag 取 START_FLYING(42) 或 STOP_FLYING(43)。
    void FlyArmGesture(int flyFlag) {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_fly.gestureStep = 1;
        m_fly.gestureFlyFlag = flyFlag;
        m_fly.gestureWaitTicks = kFlyGestureHoldTicks;
    }

    // 按住 / 松开按键。releaseTicks>0 表示「过这么多 tick 后自动松开」，
    // 用于 fly_jump()/fly_down() 的一次性语义（0 = 一直按住，由调用方显式松开）。
    void FlySetHeld(bool jumpHeld, bool sneakHeld,
                    int jumpReleaseTicks, int sneakReleaseTicks) {
        std::lock_guard<std::mutex> lk(m_mutex);
        // 松手的那一帧要补一次 StopSneaking（服务端在创造模式下未必因为
        // 少了 SNEAKING 位就解除潜行态）。只在真->假的边沿置位一次。
        if (m_fly.holdSneak && !sneakHeld) m_fly.sneakReleaseEdge = true;
        m_fly.holdJump = jumpHeld;
        m_fly.holdSneak = sneakHeld;
        m_fly.jumpReleaseTicks = jumpHeld ? jumpReleaseTicks : 0;
        m_fly.sneakReleaseTicks = sneakHeld ? sneakReleaseTicks : 0;
    }

    // 持续移动：flags 的位号 = PlayerAuthInputData 枚举值（UP/DOWN/LEFT/RIGHT/WANT_UP/WANT_DOWN）。
    // mpFlags 传 0 且 mpVec 传 {0,0} 即表示停止移动。
    void FlySetMove(unsigned int flags, const Vec2& vec) {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_fly.moveFlags = flags;
        m_fly.moveVec = vec;
    }

    // 平滑旋转到目标角度，steps 个 tick 走完（steps<=1 即当帧到位）。
    // 起点取「当前正在旋转的本帧角度」而不是 headRotation —— 连续下发两次
    // fly_rotate 时才能从半途接着走，而不是跳回起点。
    void FlyBeginRotate(float targetPitch, float targetYaw, int steps) {
        std::lock_guard<std::mutex> lk(m_mutex);
        const float fromPitch = m_fly.rotateActive ? m_fly.rotPitch : headRotation.x;
        const float fromYaw   = m_fly.rotateActive ? m_fly.rotYaw   : headRotation.y;
        m_fly.rotFromPitch = fromPitch;
        m_fly.rotFromYaw   = fromYaw;
        m_fly.rotDeltaPitch = FlyClampPitch(targetPitch) - fromPitch;
        m_fly.rotDeltaYaw   = FlyNormalizeAngle(targetYaw - fromYaw);
        m_fly.rotStep = 0;
        m_fly.rotTotalSteps = steps < 1 ? 1 : steps;
        m_fly.rotPitch = fromPitch;
        m_fly.rotYaw   = fromYaw;
        m_fly.rotateActive = true;
    }

    void FlyCancelRotate() {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_fly.rotateActive = false;
    }

    FlyState FlySnapshot() const {
        std::lock_guard<std::mutex> lk(m_mutex);
        return m_fly;
    }

    // tick 线程唯一入口：一次加锁完成「推进 + 取快照」，返回本帧要消费的状态。
    // 由 CallbackManager::runLoopAuthInput（仅当 Params::fly_enabled 为真时）调用，
    // 因此正常路径上每秒 20 次、每次一把锁 —— 与 snapshotInput() 同量级，可忽略。
    FlyState FlyTickAdvance() {
        std::lock_guard<std::mutex> lk(m_mutex);

        // ① 一次性按键的自动松开：先把计数减到 0 的那一帧就松开，
        //    所以「按住 N 个 tick」的语义是精确的（不是 N+1）。
        if (m_fly.jumpReleaseTicks > 0 && --m_fly.jumpReleaseTicks == 0) {
            m_fly.holdJump = false;
        }
        if (m_fly.sneakReleaseTicks > 0 && --m_fly.sneakReleaseTicks == 0) {
            m_fly.holdSneak = false;
        }

        // ② 平滑旋转：先推进再取快照，本帧拿到的是插值后的角度。
        if (m_fly.rotateActive) {
            ++m_fly.rotStep;
            float t = (float)m_fly.rotStep / (float)m_fly.rotTotalSteps;
            if (t > 1.0f) t = 1.0f;
            m_fly.rotPitch = FlyClampPitch(m_fly.rotFromPitch + m_fly.rotDeltaPitch * t);
            m_fly.rotYaw   = FlyNormalizeAngle(m_fly.rotFromYaw + m_fly.rotDeltaYaw * t);
            if (t >= 1.0f) {
                // 到位：把最终角度写进权威状态（headRotation），旋转结束后仍然保持这个朝向
                // —— 与 prism.rotate() 直接写 headRotation 的语义对齐。
                headRotation = Vec2{ m_fly.rotPitch, m_fly.rotYaw };
                headYaw = m_fly.rotYaw;
                m_fly.rotateActive = false;
            }
        }

        const FlyState f = m_fly;   // ③ 本帧快照（手势步号在 f 里，消费者据此决定加哪些位）
        m_fly.sneakReleaseEdge = false;   // 边沿标记只给一帧

        // ④ 手势步骤推进放在取快照**之后**：本帧发出的是 f 里的步号，下一步留给下一帧。
        if (m_fly.gestureStep != 0) {
            if (m_fly.gestureWaitTicks > 0) --m_fly.gestureWaitTicks;
            if (m_fly.gestureWaitTicks == 0) {
                if (m_fly.gestureStep >= 3) {
                    m_fly.gestureStep = 0;          // 三步走完，之后交给 requested 维持
                } else {
                    ++m_fly.gestureStep;
                    m_fly.gestureWaitTicks = kFlyGestureHoldTicks;
                }
            }
        }
        return f;
    }

private:
    // 起降手势每步维持的 tick 数：6 × 50ms = 300ms，与 prism-toolbox-bot
    // fly.go::sendFlyingInput 的两步间隔一致（那里是 time.Sleep(300ms)）。
    static constexpr int kFlyGestureHoldTicks = 6;

    // mutable：GetSnapshot() 是 const 成员，仍需要加锁
    mutable std::mutex m_mutex;
    // 新版新增的可用性标志（状态本体仍存在上面的公开字段里）
    bool m_available = false;
    bool m_positionAvailable = false;
    // 本会话内坐标是否被写过（Reset 清零）。与 m_positionAvailable 的区别见
    // HasPositionEverSetDirect() 的注释：后者是「服务端已对账」，前者只是「不是初始零值」。
    bool m_positionTouched = false;
    bool m_rotationAvailable = false;
    FlyState m_fly;
};
