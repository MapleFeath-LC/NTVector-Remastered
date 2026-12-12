// ---------------------------------------------------------------------------
// 协议线格式回归测试（红 -> 绿），覆盖本轮改动的两个「发了/读了但编码不对」的包。
//
// 为什么需要它：这两处都属于「错错相抵」型缺陷 —— 现场看起来是好的，所以静态读代码
// 永远得不出结论，只有把字节序列钉下来才敢改。两个包的判据都来自
// tools/minecraft-data_1.21.120_protocol.json，并与 flowers-for-machines 的
// Go 实现交叉核对过。
//
// 一、PlayerAction（ID 36）
//   协议：action = zigzag32、position/result_position = BlockCoordinates
//         (x=zigzag32, y=varint, z=zigzag32)、face = zigzag32
//   原实现：全部走 WriteVarUInt（纯 LEB128）。
//   错错相抵：ClientInstance::respawn() 写的是 ActionType=0x0E(14=dimension_change_ack)
//   与 BlockFace=1，经纯 LEB128 送出后，服务端按 zigzag 解回来恰好是
//     0x0E -> 7 (respawn)、0x01 -> -1
//   即**线上行为正确、代码错误**。所以修编码的同时必须把常量改成真实值
//   （7 / -1），否则等于偷偷改了线上行为。t1c 就是钉死这一点的。
//
// 二、ChangeDimension（ID 61）
//   协议：dimension = zigzag32、position = vec3f(3×float32)、respawn = bool、
//         loading_screen_id = option<lu32>
//   原实现：dimension 当 u8 读、position 按 3×double 读 24 字节、末尾多读 string+bool
//   ⇒ 从 position 起全部错位。t4 用协议字节流喂进去，验证解出来的每个字段。
//
// 三、Respawn（ID 45）
//   入站：死亡 -> 重生序列。服务端连发**两个** Respawn（state 0 再 state 1），
//   CallbackManager::onIDRespawn 按 State 分流；state=1 那一支还会把包里的
//   position 写进本地玩家（LocalPlayer::SetPosition）⇒ 字段错位 = 把垃圾坐标顶给服务端。
//   出站：客户端只回**一个** Respawn{state=2 ClientReadyToSpawn}。
//
// 四、ServerboundLoadingScreen（ID 312）
//   ⚠ 本组钉的是「凭空 end」这个历史缺陷：`B8 02 04 00` 曾在 ClientInstance::respawn()
//   里被无配对 start 地发出去，换来 Disconnect reason=49 (unexpected_packet)。
//   帧本身没错，错的是「谁在什么时候发」——发包点由 tools/_audit_loading_screen.py 守。
//   包 ID 312 的 varint 是两字节 B8 02；写成 308(B4 02) 会被服务端当 set_hud 丢掉。
//
// 编译运行：bash tools/packet_wire_test.sh
// ---------------------------------------------------------------------------
#include "Packets/PlayerAction.h"
#include "Packets/ChangeDimension.h"
#include "Packets/Respawn.h"
#include "Packets/ServerboundLoadingScreen.h"
#include "Packets/MovePlayer.h"
#include "Packets/Disconnect.h"
// 第 71 轮（M25）新增：物品堆栈事务一族
#include "Packets/InventoryTransaction.h"
#include "Packets/PlayerHotBar.h"
#include "Packets/ItemStackRequest.h"
#include "Packets/ItemStackResponse.h"

#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

static std::string Hex(const std::vector<unsigned char>& v) {
    static const char* k = "0123456789ABCDEF";
    std::string s;
    for (unsigned char c : v) {
        s += k[c >> 4];
        s += k[c & 0x0F];
        s += ' ';
    }
    if (!s.empty()) s.pop_back();
    return s;
}

static int g_fail = 0;

// ---------------------------------------------------------------------------
// 单文件 harness 的链接桩。
// LOG 宏虽然在 Params::logger 为 false 时短路、根本不调用 Logger，但**符号引用还在**，
// 链接期必须能找到定义（否则 LNK2019）。本工程的正式 Logger.cpp 依赖 Python/配置加载，
// 拖进来会把 harness 变重，故这里只补「足够链接通过、绝不被执行」的最小实现。
// isEnabled/log 在 Logger.h 里已是 inline/template，只有 getInstance 需要定义。
// Params::logger 默认 false，因此下面这个函数在测试里一次都不会被调到。
// ⚠ Params 是 **class**（不是 namespace），静态成员定义必须写成 `bool Params::logger`，
//   且必须先包含 StartupParams.h（PacketBase.h 也会间接引入，但这里要早于定义处）。
// ---------------------------------------------------------------------------
#include "StartupParams.h"
bool Params::logger = false;   // 定义（LOG 宏短路用的开关）

#include "Logger.h"
// 构造函数是 private 的（正式实现见 Logger.cpp，它会读配置/探终端颜色）。
// harness 只需一个能链接过、绝不被调用的空壳：Params::logger 恒 false ⇒ log() 短路。
Logger::Logger() : enabledCategories_(0), colorEnabled_(false) {}
Logger& Logger::getInstance() {
    static Logger inst;
    return inst;
}

static void CheckBytes(const char* name, const std::vector<unsigned char>& got,
                       const std::vector<unsigned char>& want) {
    const std::string g = Hex(got), w = Hex(want);
    if (g == w) {
        printf("  PASS  %-30s %s\n", name, g.c_str());
    } else {
        printf("  FAIL  %-30s\n        got =%s\n        want=%s\n", name, g.c_str(), w.c_str());
        ++g_fail;
    }
}

static void CheckInt(const char* name, long long got, long long want) {
    if (got == want) {
        printf("  PASS  %-30s %lld\n", name, got);
    } else {
        printf("  FAIL  %-30s got=%lld want=%lld\n", name, got, want);
        ++g_fail;
    }
}

static void CheckFloat(const char* name, float got, float want) {
    if (got == want) {
        printf("  PASS  %-30s %g\n", name, (double)got);
    } else {
        printf("  FAIL  %-30s got=%g want=%g\n", name, (double)got, (double)want);
        ++g_fail;
    }
}

// 用独立编码器手算 PlayerAction 参考字节（不经过 PlayerAction::Serializ，
// 避免「用被测物验证被测物」）。
static std::vector<unsigned char> RefPlayerAction(int32_t action, Vec3d bp, Vec3d rp, int face) {
    BinaryWriter w(32);
    w.WriteVarUInt32(IDPlayerAction);      // 包头 varint（36 -> 0x24）
    w.WriteVarUInt64(0);                   // runtime_entity_id: varint64
    w.WriteVarInt(action);                 // action: zigzag32
    w.WriteUBlockPos(bp);                  // BlockCoordinates
    w.WriteUBlockPos(rp);
    w.WriteVarInt(face);                   // face: zigzag32
    return w.vect();
}

static void TestPlayerAction() {
    printf("\n[1] PlayerAction(36)\n");

    // t1 / t1b：respawn 且 face=0 —— 与修正前实测字节比对。
    {
        PlayerAction p;
        p.EntityRuntimeID = 0;
        p.ActionType = 7;                       // PlayerActionRespawn
        CheckBytes("t1 respawn(action=7)", p.Serializ(), RefPlayerAction(7, {}, {}, 0));
        const unsigned char kBefore[] = { 0x24, 0x00, 0x0E, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };
        CheckBytes("t1b 与修正前字节相同", p.Serializ(),
                   std::vector<unsigned char>(kBefore, kBefore + sizeof(kBefore)));
    }

    // t1c：ClientInstance::respawn() 的**真实构造成分**（ActionType=7、BlockFace=-1）。
    // 修正前该路径发的是 ActionType=0x0E + BlockFace=1（纯 LEB128），
    // 修正后 zigzag(7)=0x0E、zigzag(-1)=0x01 —— 字节必须完全相同。
    // 这项一旦变红，说明 respawn() 的线上行为被改动了。
    {
        PlayerAction p;
        p.EntityRuntimeID = 0;
        p.ActionType = 7;
        p.BlockFace = -1;
        const unsigned char kRespawnBefore[] = {
            0x24, 0x00, 0x0E, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01
        };
        CheckBytes("t1c respawn() 真实构造", p.Serializ(),
                   std::vector<unsigned char>(kRespawnBefore, kRespawnBefore + sizeof(kRespawnBefore)));
    }

    // t2：维度切换回执用的 action=14(dimension_change_ack) -> zigzag(14)=28=0x1C。
    {
        PlayerAction p;
        p.ActionType = 14;
        CheckBytes("t2 dimchange(action=14)", p.Serializ(), RefPlayerAction(14, {}, {}, 0));
    }

    // t3：非零坐标 —— x/z 走 zigzag 而 y 走纯 varint，正是原实现写错的地方。
    {
        PlayerAction p;
        p.ActionType = 14;
        p.BlockPosition = Vec3d{ -5, 64, 7 };
        p.BlockFace = -1;
        CheckBytes("t3 负坐标/负面", p.Serializ(),
                   RefPlayerAction(14, Vec3d{ -5, 64, 7 }, {}, -1));
    }
}

static void TestChangeDimension() {
    printf("\n[2] ChangeDimension(61)\n");

    // ⚠ 本工程的约定是「Serializ() 含包 ID、Deserializ() 只吃包体」——
    //   回调拿到的也是 HandlePacket 剥掉包头之后的 body。所以造报文时要分开：
    //   先拼 body，再单独把包头前置，喂给 Deserializ 的必须是 body。
    auto MakeBody = [](int32_t dim, float x, float y, float z, bool respawn,
                       bool hasLsid, uint32_t lsid) {
        BinaryWriter w(64);
        w.WriteVarInt32(dim);              // dimension: zigzag32
        w.WriteFloat(x);
        w.WriteFloat(y);
        w.WriteFloat(z);
        w.WriteBool(respawn);
        w.WriteBool(hasLsid);              // option 前缀
        if (hasLsid) w.WriteUInt32(lsid);
        return w.vect();
    };
    auto WithHeader = [](const std::vector<unsigned char>& body) {
        BinaryWriter w(80);
        w.WriteVarUInt32(IDChangeDimension);
        w.Write(body.data(), body.size());
        return w.vect();
    };

    // t4：dimension=1，position=(100.5, -64.0, 200.25)，respawn=true，loading_screen_id=0xDEADBEEF
    {
        const std::vector<unsigned char> body =
            MakeBody(1, 100.5f, -64.0f, 200.25f, true, true, 0xDEADBEEFu);
        printf("  body  = %s\n", Hex(body).c_str());
        printf("  wire  = %s\n", Hex(WithHeader(body)).c_str());

        ChangeDimension pkt;
        pkt.Deserializ(body);
        CheckInt("t4 dimension", pkt.Dimension, 1);
        CheckFloat("t4 position.x", pkt.Position.x, 100.5f);
        CheckFloat("t4 position.y", pkt.Position.y, -64.0f);
        CheckFloat("t4 position.z", pkt.Position.z, 200.25f);
        CheckInt("t4 respawn", pkt.Respawn ? 1 : 0, 1);
        CheckInt("t4 has_loading_screen_id", pkt.HasLoadingScreenID ? 1 : 0, 1);
        CheckInt("t4 loading_screen_id", (long long)pkt.LoadingScreenID, 0xDEADBEEFLL);
    }

    // t5：可选段缺席（末尾只有一个 0x00 前缀）时不得把 HasLoadingScreenID 置真。
    {
        ChangeDimension p2;
        p2.Deserializ(MakeBody(2, -1.25f, 70.0f, 0.0f, false, false, 0));
        CheckInt("t5 dimension", p2.Dimension, 2);
        CheckFloat("t5 position.x", p2.Position.x, -1.25f);
        CheckFloat("t5 position.y", p2.Position.y, 70.0f);
        CheckInt("t5 respawn", p2.Respawn ? 1 : 0, 0);
        CheckInt("t5 has_loading_screen_id", p2.HasLoadingScreenID ? 1 : 0, 0);
    }

    // t6：Serializ 出的**含包头整帧**必须等于 WithHeader(MakeBody(...))；
    //     再剥掉包头喂回 Deserializ，字段应完全一致。
    {
        ChangeDimension p3;
        p3.Dimension = 2;
        p3.Position = Vec3{ 1.5f, 2.5f, 3.5f };
        p3.Respawn = true;
        p3.HasLoadingScreenID = true;
        p3.LoadingScreenID = 7u;
        const std::vector<unsigned char> frame = p3.Serializ();
        CheckBytes("t6 Serializ 整帧", frame,
                   WithHeader(MakeBody(2, 1.5f, 2.5f, 3.5f, true, true, 7u)));

        ChangeDimension back;
        back.Deserializ(MakeBody(2, 1.5f, 2.5f, 3.5f, true, true, 7u));
        CheckInt("t6 roundtrip dimension", back.Dimension, 2);
        CheckFloat("t6 roundtrip position.y", back.Position.y, 2.5f);
        CheckInt("t6 roundtrip respawn", back.Respawn ? 1 : 0, 1);
        CheckInt("t6 roundtrip loading_screen_id", (long long)back.LoadingScreenID, 7);
    }
}

// 用独立编码器手算 Respawn 参考字节（不经过 Respawn::Serializ，避免「用被测物验证被测物」）。
static std::vector<unsigned char> RefRespawn(Vec3 pos, uint8_t state, uint64_t eid) {
    BinaryWriter w(32);
    w.WriteVarUInt32(IDRespawn);           // 45 -> 0x2D
    w.WriteFloat(pos.x);
    w.WriteFloat(pos.y);
    w.WriteFloat(pos.z);
    w.WriteUInt8(state);
    w.WriteVarUInt64(eid);
    return w.vect();
}

// 造 Respawn 的**包体**（Deserializ 只吃包体，见 [2] 的说明）。
static std::vector<unsigned char> RespawnBody(Vec3 pos, uint8_t state, uint64_t eid) {
    BinaryWriter w(32);
    w.WriteFloat(pos.x);
    w.WriteFloat(pos.y);
    w.WriteFloat(pos.z);
    w.WriteUInt8(state);
    w.WriteVarUInt64(eid);
    return w.vect();
}

static void TestRespawn() {
    printf("\n[3] Respawn(45)\n");

    // t7：服务端第一个包 —— state=0 (SearchingForSpawn)，position 无意义（服务端发 0）。
    //     onIDRespawn 落到 RespawnStateSearchingForSpawn 分支 -> ci->respawn()。
    {
        Respawn rs;
        rs.Deserializ(RespawnBody(Vec3{ 0, 0, 0 }, 0, 1099511627776ull));
        CheckInt("t7 state(SearchingForSpawn)", rs.State, 0);
        CheckInt("t7 eid(2^40)", (long long)rs.EntityRuntimeID, 1099511627776ll);
        CheckFloat("t7 position.x", rs.Position.x, 0.0f);
    }

    // t8：服务端第二个包 —— state=1 (ReadyToSpawn)，position 是**真正的重生坐标**。
    //     这一支现在会把 position 写进本地玩家（LocalPlayer::SetPosition + readyPosDeltaDirty），
    //     ⇒ 字段一错位就是把垃圾坐标顶给服务端。
    {
        Respawn rs;
        rs.Deserializ(RespawnBody(Vec3{ -12.5f, 64.0f, 33.25f }, 1, 12345ull));
        CheckInt("t8 state(ReadyToSpawn)", rs.State, 1);
        CheckFloat("t8 position.x", rs.Position.x, -12.5f);
        CheckFloat("t8 position.y", rs.Position.y, 64.0f);
        CheckFloat("t8 position.z", rs.Position.z, 33.25f);
        CheckInt("t8 eid", (long long)rs.EntityRuntimeID, 12345);
    }

    // t9：客户端回执 Respawn{state=2}（ClientInstance::respawn() 的第一个包）。
    //     eid 用非零值，顺带钉住「varint64 排在最后一个字段」这个顺序。
    {
        Respawn rs;
        rs.Position = Vec3();
        rs.State = 2;
        rs.EntityRuntimeID = 77;
        const unsigned char kWire[] = {
            0x2D,                                       // 包 ID 45
            0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,         // position = (0,0,0)
            0x02,                                       // state = 2 ClientReadyToSpawn
            0x4D                                        // runtime_entity_id = 77
        };
        CheckBytes("t9 ClientReadyToSpawn 帧", rs.Serializ(),
                   std::vector<unsigned char>(kWire, kWire + sizeof(kWire)));
        CheckBytes("t9 与参考编码器一致", rs.Serializ(), RefRespawn(Vec3(), 2, 77));
    }
}

static void TestLoadingScreen() {
    printf("\n[4] ServerboundLoadingScreen(312)\n");

    // t10：进服 Start（FFM conn.go:1286 那一处，本工程在 onItemRegistry 发）。
    //      type 是 zigzag32：1 -> 0x02；原实现 WriteUInt8(1) 送 0x01 会被服务端解成 0(Unknown)。
    {
        ServerboundLoadingScreen s;
        s.Type = ServerboundLoadingScreen::LoadingScreenTypeStart;
        const unsigned char kWire[] = { 0xB8, 0x02, 0x02, 0x00 };
        CheckBytes("t10 start(无 id)", s.Serializ(),
                   std::vector<unsigned char>(kWire, kWire + sizeof(kWire)));
    }

    // t11：End。⚠ 这一帧（B8 02 04 00）正是历史缺陷里被**凭空发送**的那一帧 ——
    //      帧本身合法，非法的是「没有配对的 start」，实服后果是 reason=49
    //      (unexpected_packet)。发包点由 tools/_audit_loading_screen.py 静态守。
    {
        ServerboundLoadingScreen s;
        s.Type = ServerboundLoadingScreen::LoadingScreenTypeEnd;
        const unsigned char kWire[] = { 0xB8, 0x02, 0x04, 0x00 };
        CheckBytes("t11 end(无 id)", s.Serializ(),
                   std::vector<unsigned char>(kWire, kWire + sizeof(kWire)));
    }

    // t12：带 loading_screen_id（维度切换回执用，id 取自 ChangeDimension 的可选段）。
    {
        ServerboundLoadingScreen s;
        s.Type = ServerboundLoadingScreen::LoadingScreenTypeStart;
        s.HasLoadingScreenID = true;
        s.LoadingScreenID = 0xDEADBEEFu;
        const unsigned char kWire[] = { 0xB8, 0x02, 0x02, 0x01, 0xEF, 0xBE, 0xAD, 0xDE };
        CheckBytes("t12 start(带 id)", s.Serializ(),
                   std::vector<unsigned char>(kWire, kWire + sizeof(kWire)));
    }

    // t13：包 ID 必须是 312(B8 02)，不是 308(B4 02) —— 后者在 1.21.120 里是 set_hud。
    {
        ServerboundLoadingScreen s;
        s.Type = ServerboundLoadingScreen::LoadingScreenTypeStart;
        const std::vector<unsigned char> f = s.Serializ();
        CheckInt("t13 包头首字节 0xB8", f.size() > 0 ? (long long)f[0] : -1, 0xB8);
        CheckInt("t13 包头次字节 0x02", f.size() > 1 ? (long long)f[1] : -1, 0x02);
    }
}

// ---------------------------------------------------------------------------
// 五、MovePlayer（ID 19，**双向**包）
//   入站：服务端发起的传送用 mode=2 标记，这是 onIDMovePlayer 判「要不要回
//         PlayerAuthInput{InputFlagHandledTeleport}」的唯一协议判据
//         （FFM handleMovePlayer 用的就是它；改造前本工程根本没解析 mode，
//          只能用「位移 > 10 格」猜，近距离传送会漏）。
//   出站：engine.move()（mode=2 teleport）/ add_head_x/y（mode=3 rotation）发的是
//         **客户端 -> 服务端** 的 MovePlayer。runtime_entity_id 原实现写 zigzag
//         （WriteVarInt64），而 Packets/ 下另外 9 处写 EntityRuntimeID 一律
//         WriteVarUInt64（纯 LEB128）⇒ 服务端解出的 id 与我方对不上、实体匹配失败、
//         传送被丢弃。t17 把新字节序列钉死（id=77 -> 单字节 0x4D，不是 0x9A 0x01）。
//   第 59 轮新增：入站的 on_ground（紧跟 mode）开始被消费 —— 它是服务端对「我方当时
//         在不在空中」的权威回答，出站侧在 Params::pos_gravity 打开时回填它。
//         t18 钉住解析值，t19 钉住「截断包不得覆盖成员默认值」。
// ---------------------------------------------------------------------------
static void TestMovePlayer() {
    printf("\n[5] MovePlayer(19)\n");

    // 造包体（Deserializ 只吃包体，见 [2] 的说明）：
    // runtime_id(varint64) position(vec3f) pitch/yaw/head_yaw(lf32) mode(u8) on_ground(bool) ...
    // ⚠ on_ground 必须带上：它是 mode 之后的下一个字段（协议 JSON packet_move_player 与
    //   FFM move_player.go 一致），第 59 轮起 MovePlayer::Deserializ 会读它 ——
    //   少了这个字节，这段包体就不再是合法包形（截断包的默认值行为另由 t19 单独钉住）。
    auto Body = [](uint64_t rid, Vec3 pos, float pitch, float yaw, float headYaw, uint8_t mode,
                   bool onGround = true) {
        BinaryWriter w(64);
        w.WriteVarUInt64(rid);
        w.WriteFloat(pos.x);
        w.WriteFloat(pos.y);
        w.WriteFloat(pos.z);
        w.WriteFloat(pitch);
        w.WriteFloat(yaw);
        w.WriteFloat(headYaw);
        w.WriteUInt8(mode);
        w.WriteBool(onGround);
        return w.vect();
    };

    // t14：mode=teleport(2)。位序判据：mode 紧跟 head_yaw（协议 JSON 与 FFM 一致）。
    {
        MovePlayer mp;
        mp.Deserializ(Body(77, Vec3{ -12.5f, 64.0f, 33.25f }, 10.0f, 20.0f, 30.0f, MoveModeTeleport));
        CheckInt("t14 mode(teleport)", mp.Mode, 2);
        CheckInt("t14 runtime_id", (long long)mp.EntityRuntimeID, 77);
        CheckFloat("t14 position.x", mp.Position.x, -12.5f);
        CheckFloat("t14 position.y", mp.Position.y, 64.0f);
        CheckFloat("t14 pitch", mp.Pitch, 10.0f);
        CheckFloat("t14 yaw", mp.Yaw, 20.0f);
        CheckFloat("t14 head_yaw", mp.HeadYaw, 30.0f);
    }

    // t15：mode=normal(0) —— 普通移动**不得**被判成传送（否则每帧都多发一次回执）。
    {
        MovePlayer mp;
        mp.Deserializ(Body(77, Vec3{ 1.0f, 2.0f, 3.0f }, 0, 0, 0, MoveModeNormal));
        CheckInt("t15 mode(normal)", mp.Mode, 0);
        CheckInt("t15 非 teleport", mp.Mode == MoveModeTeleport ? 1 : 0, 0);
    }

    // t16：带上 mode==teleport 的附加段与 tick（本工程入站**刻意不解析**尾部字段）——
    //      尾随字节不得影响 mode / position / on_ground 的解析结果。
    {
        std::vector<unsigned char> b = Body(77, Vec3{ 1, 2, 3 }, 0, 0, 0, MoveModeTeleport, false);
        BinaryWriter w(88);
        w.Write(b.data(), b.size());
        w.WriteVarUInt64(0);      // ridden_runtime_id（on_ground 之后、teleport 附加段之前）
        w.WriteInt32(3);          // cause = command
        w.WriteInt32(0);          // source_entity_type
        w.WriteVarUInt64(9);      // tick
        MovePlayer mp;
        mp.Deserializ(w.vect());
        CheckInt("t16 带附加段仍是 teleport", mp.Mode, 2);
        CheckFloat("t16 position.z 不受尾段影响", mp.Position.z, 3.0f);
        CheckInt("t16 on_ground 不受尾段影响", mp.OnGround ? 1 : 0, 0);
    }

    // t17：出站整帧（engine.move() 的构造成分）。runtime_entity_id=77 必须是
    //      单字节 0x4D（纯 LEB128）；写 zigzag 会变成 0x9A 0x01 —— 那就是实体匹配失败的成因。
    {
        MovePlayer mp;
        mp.EntityRuntimeID = 77;
        mp.Position = Vec3{ 1.0f, 2.0f, 3.0f };
        mp.Pitch = mp.Yaw = mp.HeadYaw = 0;
        mp.Mode = MoveModeTeleport;
        mp.OnGround = true;
        mp.RiddenRuntimeID = 0;
        mp.Cause = 3;                // command
        mp.SourceEntityType = 0;
        mp.Tick = 0;
        const std::vector<unsigned char> f = mp.Serializ();
        CheckInt("t17 包 ID 首字节", f.size() > 0 ? (long long)f[0] : -1, 0x13);
        CheckInt("t17 runtime_id=纯LEB128(0x4D)", f.size() > 1 ? (long long)f[1] : -1, 0x4D);

        // 独立编码器手算参考帧（不用被测物验证被测物）
        BinaryWriter w(64);
        w.WriteVarUInt32(IDMovePlayer);
        w.WriteVarUInt64(77);
        w.WriteFloat(1.0f);
        w.WriteFloat(2.0f);
        w.WriteFloat(3.0f);
        w.WriteFloat(0);
        w.WriteFloat(0);
        w.WriteFloat(0);
        w.WriteUInt8(MoveModeTeleport);
        w.WriteBool(true);
        w.WriteVarUInt(0);
        w.WriteInt32(3);
        w.WriteInt32(0);
        w.WriteVarInt64(0);
        CheckBytes("t17 出站整帧", f, w.vect());
    }

    // t18：on_ground 解析（第 59 轮新增消费的字段）。它在 mode 之后、ridden_runtime_id
    //      之前 —— 位序错一格就会把 ridden_runtime_id 的首字节当成它读到。
    {
        MovePlayer mp;
        mp.Deserializ(Body(77, Vec3{ 1, 2, 3 }, 0, 0, 0, MoveModeNormal, false));
        CheckInt("t18 on_ground=false（空中）", mp.OnGround ? 1 : 0, 0);

        MovePlayer mp2;
        mp2.Deserializ(Body(77, Vec3{ 1, 2, 3 }, 0, 0, 0, MoveModeNormal, true));
        CheckInt("t18 on_ground=true（地面）", mp2.OnGround ? 1 : 0, 1);
    }

    // t19：包体在 mode 之后**截断**（没有 on_ground 字节）。BinaryReader 越界不抛异常、
    //      ReadBool 会把值静默置 false；本工程用 remaining() 守卫住，必须**保持成员默认 true**
    //      —— 否则一个截断包会让 pos_gravity 打开时的机器人凭空下坠。
    {
        std::vector<unsigned char> b = Body(77, Vec3{ 1, 2, 3 }, 0, 0, 0, MoveModeNormal, true);
        b.pop_back();                     // 去掉 on_ground 字节
        MovePlayer mp;
        mp.Deserializ(b);
        CheckInt("t19 截断包不覆盖 on_ground（保持默认 true）", mp.OnGround ? 1 : 0, 1);
        CheckInt("t19 截断包仍解出 mode", mp.Mode, 0);
    }
}

// ---------------------------------------------------------------------------
// 六、Disconnect（ID 5，**双向**包）
//   入站：服务端踢人（reason 是 DisconnectFailReason = zigzag32）。
//   出站：客户端主动离服 —— 本轮新增 Serializ()，供 ClientInstance::quitGame() 用。
//   参考实现：prism bot-apk/bot_conn.go:1216、FFM core/minecraft/listener.go:190。
//   ⚠ reason 必须是 zigzag32（WriteVarInt）；写成纯 LEB128 会把 4 读成 8 之类的
//     另一个有意义的原因。t20 用「写 4 得 0x08」钉死这一点（zigzag 4 -> 8，LEB128 4 -> 4）。
// ---------------------------------------------------------------------------
static void TestDisconnect() {
    printf("\n[6] Disconnect(5)\n");

    // t20：hide=true、base reason=0（客户端主动离开）。
    //      帧：05 | 00(reason zigzag of 0) | 01(hide) —— hide 为真时没有后续字段。
    {
        Disconnect d;
        d.reason = 0;
        d.hideDisconnectReason = true;
        const unsigned char kWire[] = { 0x05, 0x00, 0x01 };
        CheckBytes("t20 出站 hide=true", d.Serializ(),
                   std::vector<unsigned char>(kWire, kWire + sizeof(kWire)));
    }

    // t21：hide=false + message。reason=4 -> zigzag -> 0x08（不是 0x04）。
    //      帧：05 | 08 | 00 | 02 'b' 'y' | 00(filtered_message 空)
    {
        Disconnect d;
        d.reason = 4;
        d.hideDisconnectReason = false;
        d.message = "by";
        const unsigned char kWire[] = { 0x05, 0x08, 0x00, 0x02, 'b', 'y', 0x00 };
        CheckBytes("t21 出站 hide=false + message", d.Serializ(),
                   std::vector<unsigned char>(kWire, kWire + sizeof(kWire)));
    }

    // t22：Serializ 与 Deserializ 互逆 —— 把出站帧的**包体**喂回入站解析，字段必须逐字相等。
    //      这是「出站编码没写错」的独立判据（不依赖手写字面量），也与入站侧的
    //      ZigZagDecode32 成对验证。
    //      ⚠ 边界：Serializ() 产出的是「包 ID + 包体」整帧，而 Deserializ() 只吃**包体**
    //        ——接收路径（ConnectInstance.cpp:737-822）先 ReadVarUInt32 把 ID 单独摘出来，
    //        再把 payload 交给 invokeCallback。所以这里必须先剥掉 ID 头（id=5 是 1 字节）。
    //        把整帧喂进去会让 reason 从 ID 字节 0x05 开始解，得到 reason=-3 / hide=1
    //        这种「看起来像编码错、其实是测试错」的假失败。
    {
        Disconnect out;
        out.reason = 111;
        out.hideDisconnectReason = false;
        out.message = "leaving now";
        out.filteredMessage = "leaving ***";
        const std::vector<unsigned char> frame = out.Serializ();
        const std::vector<unsigned char> body(frame.begin() + 1, frame.end());   // 剥掉 1 字节包 ID

        Disconnect back;
        back.Deserializ(body);
        CheckInt("t22 往返 reason", back.reason, 111);
        CheckInt("t22 往返 hide", back.hideDisconnectReason ? 1 : 0, 0);
        CheckInt("t22 往返 message 相等", back.message == out.message ? 1 : 0, 1);
        CheckInt("t22 往返 filtered_message 相等",
                 back.filteredMessage == out.filteredMessage ? 1 : 0, 1);
    }

    // t23：包头占 1 字节（id=5 的 varint 是单字节 0x05）。
    //      id ≥128 才需要 WriteVarUInt32 的两字节形式，这里确认没有多写。
    {
        Disconnect d;
        d.hideDisconnectReason = true;
        const std::vector<unsigned char> f = d.Serializ();
        CheckInt("t23 整帧长度", (long long)f.size(), 3);
        CheckInt("t23 包头 0x05", f.size() > 0 ? (long long)f[0] : -1, 0x05);
    }
}

// ---------------------------------------------------------------------------
// 七、物品堆栈事务一族（第 71 轮，M25）
//
//  为什么钉这一组：M25 的 5 项补齐（UseHotbarItem / DropItemFromHotBar /
//  RenameItemWithAnvil）全部依赖这一族包，而它们的线格式有三个「写错了现场也看不出」的点：
//    ① InventoryTransaction 由「写死 click_block + 空气手持」参数化为
//       ActionType + HeldItem + BlockRuntimeID —— 默认值下必须与旧字节**逐字节相同**
//       （engine.openContainer 还在走默认路径，t24 就是它的回归护栏）；
//    ② PlayerHotBar 的 window_id 是 **i8**（不是 varint）、select_slot 是 bool，
//       顺序为 selected_slot -> window_id -> select_slot；
//    ③ ItemStackRequest 的 action 是「u8 类型 + 按类型分支的负载」，
//       slot 信息里的 FullContainerName 带一个 Option<u32> 前缀（一个 bool 字节）。
//       多写/漏写这一个字节，整个请求的后续 action 全部错位 ⇒ 服务端直接拒绝。
// ---------------------------------------------------------------------------

// 独立编码器：一个「网络格式物品」（协议 JSON 的 Item）
//   zigzag32 network_id；（=0 到此为止）lu16 count；varint metadata；u8 has_stack_id；
//   [zigzag32 stack_id]；zigzag32 block_runtime_id；varint extra 长度 + extra 字节。
static void RefPutItem(BinaryWriter& w, int32_t networkId, uint16_t count, uint32_t metadata,
                       bool hasStackId, int32_t stackId, int32_t blockRtId,
                       const std::vector<unsigned char>& extra) {
    w.WriteVarInt(networkId);
    if (networkId == 0) return;
    w.WriteUInt16(count);
    w.WriteVarUInt32(metadata);
    w.WriteUInt8(hasStackId ? 1 : 0);
    if (hasStackId) w.WriteVarInt(stackId);
    w.WriteVarInt(blockRtId);
    w.WriteVarUInt32((uint32_t)extra.size());
    if (!extra.empty()) w.Write(extra.data(), extra.size());
}

// 独立编码器：StackRequestSlotInfo = FullContainerName{u8, Option<u32>} + u8 slot + zigzag32 stack_id
static void RefPutSlotInfo(BinaryWriter& w, uint8_t containerId, uint8_t slot, int32_t stackId) {
    w.WriteUInt8(containerId);
    w.WriteBool(false);          // dynamic_container_id: Option<u32> = 无值
    w.WriteUInt8(slot);
    w.WriteVarInt(stackId);
}

static void TestItemStackWire() {
    printf("\n[7] 物品堆栈事务（InventoryTransaction / PlayerHotBar / ItemStackRequest / ItemStackResponse）\n");

    // t24：**回归护栏** —— 默认构造（ActionType=0 click_block、HeldItem=air、BlockRuntimeID=0）
    //      必须与参数化之前的硬编码字节逐字节相同。engine.openContainer 就是这条路径。
    {
        InventoryTransaction it;
        const unsigned char kWire[] = {
            0x1E,                                     // 包 ID 30
            0x01,                                     // legacy_request_id = -1 (zigzag)
            0x00,                                     // legacy_transactions = 0
            0x02,                                     // transaction_type = 2 (item_use)
            0x00,                                     // actions = 0
            0x00,                                     // action_type = 0 (click_block)
            0x00,                                     // trigger_type = 0
            0x00, 0x00, 0x00,                         // block_position (0,0,0)
            0x02,                                     // face = 1 (zigzag)
            0x00,                                     // hotbar_slot = 0
            0x00,                                     // held_item = air（单个 zigzag 0）
            0,0,0,0, 0,0,0,0, 0,0,0,0,                 // player_pos = (0,0,0)
            0,0,0,0, 0,0,0,0, 0,0,0,0,                 // click_pos  = (0,0,0)
            0x00,                                     // block_runtime_id = 0
            0x00                                      // client_prediction = 0
        };
        CheckBytes("t24 默认参数 == 参数化前字节", it.Serializ(),
                   std::vector<unsigned char>(kWire, kWire + sizeof(kWire)));

        // 独立参考编码器重算一遍（不经过被测代码）
        BinaryWriter w(64);
        w.WriteVarUInt32(IDInventoryTransaction);
        w.WriteVarInt(-1);
        w.WriteVarUInt32(0);
        w.WriteVarUInt32(2);
        w.WriteVarUInt32(0);
        w.WriteVarUInt32(0);            // action_type
        w.WriteVarUInt32(0);            // trigger_type
        w.WriteVarInt(0); w.WriteVarUInt(0); w.WriteVarInt(0);
        w.WriteVarInt(1);               // face
        w.WriteVarInt(0);               // hotbar slot
        RefPutItem(w, 0, 0, 0, false, 0, 0, {});
        w.WriteVec3(Vec3{});
        w.WriteVec3(Vec3{});
        w.WriteVarUInt32(0);
        w.WriteVarUInt32(0);
        CheckBytes("t24b 与参考编码器一致", it.Serializ(), w.vect());
    }

    // t25：click_air（UseHotbarItem 的构造成分）—— ActionType=1、带真实 held_item。
    {
        InventoryTransaction it;
        it.ActionType = 1;              // click_air
        it.HotbarSlot = 3;
        it.BlockFace  = 0;              // click_air 不点方块 ⇒ face = 0
        it.HeldItem.NetworkID        = 400;
        it.HeldItem.Count            = 2;
        it.HeldItem.Metadata         = 0;
        it.HeldItem.HasStackID       = true;
        it.HeldItem.StackID          = -5;
        it.HeldItem.BlockRuntimeID   = 0;
        const std::vector<unsigned char> extra = { 0xAA, 0xBB };
        it.HeldItem.Extra            = extra;

        BinaryWriter w(96);
        w.WriteVarUInt32(IDInventoryTransaction);
        w.WriteVarInt(-1);
        w.WriteVarUInt32(0);
        w.WriteVarUInt32(2);
        w.WriteVarUInt32(0);
        w.WriteVarUInt32(1);            // action_type = click_air
        w.WriteVarUInt32(0);
        w.WriteVarInt(0); w.WriteVarUInt(0); w.WriteVarInt(0);
        w.WriteVarInt(0);               // face = 0
        w.WriteVarInt(3);               // hotbar slot = 3
        RefPutItem(w, 400, 2, 0, true, -5, 0, extra);
        w.WriteVec3(Vec3{});
        w.WriteVec3(Vec3{});
        w.WriteVarUInt32(0);
        w.WriteVarUInt32(0);
        CheckBytes("t25 click_air + 真实 held_item", it.Serializ(), w.vect());

        // 反例：held_item 不得退化成「单个 0 字节」（那就是 air，服务端不会消耗物品）
        const std::vector<unsigned char> f = it.Serializ();
        CheckInt("t25b 帧长 > 空气持有时", (long long)f.size() > 39 ? 1 : 0, 1);
    }

    // t26：PlayerHotBar(48) —— varint selected_slot + i8 window_id + bool select_slot。
    //      slot=3 / window_id=0 / select=true ⇒ 30 03 00 01。
    {
        PlayerHotBar hb;
        hb.SelectedSlot = 3;
        hb.WindowID     = 0;
        hb.SelectSlot   = true;
        const unsigned char kWire[] = { 0x30, 0x03, 0x00, 0x01 };
        CheckBytes("t26 PlayerHotBar(slot=3)", hb.Serializ(),
                   std::vector<unsigned char>(kWire, kWire + sizeof(kWire)));

        hb.SelectedSlot = 8;
        hb.SelectSlot   = false;
        const unsigned char kWire2[] = { 0x30, 0x08, 0x00, 0x00 };
        CheckBytes("t26b slot=8 / select=false", hb.Serializ(),
                   std::vector<unsigned char>(kWire2, kWire2 + sizeof(kWire2)));
    }

    // t27：ItemStackRequest(147) 单条 drop action（DropItemFromHotBar 的构造成分）。
    //      request_id = -1（zigzag 单字节 0x01）；action: u8 type=3 + u8 count
    //      + FullContainerName(28, Option=false) + u8 slot + zigzag32 stack_id + bool randomly。
    {
        ItemStackRequest req;
        ItemStackRequestEntry e;
        e.RequestID = -1;
        StackRequestAction a;
        a.Type   = kSRDrop;
        a.Count  = 4;
        a.Source.ContainerID = kContHotbar;      // 28
        a.Source.Slot        = 3;
        a.Source.StackID     = 77;
        a.Randomly           = false;
        e.Actions.push_back(a);
        req.Requests.push_back(e);

        BinaryWriter w(64);
        w.WriteVarUInt32(IDItemStackRequest);    // 147 -> 0x93 0x01
        w.WriteVarUInt(1);                       // requests 计数
        w.WriteVarInt(-1);                       // request_id: zigzag32
        w.WriteVarUInt(1);                       // actions 计数
        w.WriteUInt8(kSRDrop);                   // type_id = 3
        w.WriteUInt8(4);                         // count
        RefPutSlotInfo(w, kContHotbar, 3, 77);   // source
        w.WriteBool(false);                      // randomly
        w.WriteVarUInt(0);                       // custom_names 计数
        CheckBytes("t27 drop 事务整帧", req.Serializ(), w.vect());

        CheckInt("t27b 包 ID 首字节 0x93", req.Serializ().size() > 0 ? (long long)req.Serializ()[0] : -1, 0x93);
    }

    // t28：ItemStackRequest 的 three-request 铁砧改名链 —— 只钉「第一个 action 是 optional(15)
    //      且负载是 varint + li32」这一处最容易写错的地方（li32 = 定长小端 4 字节）。
    {
        ItemStackRequest req;
        ItemStackRequestEntry e;
        e.RequestID = -3;
        StackRequestAction opt;
        opt.Type = kSROptional;
        opt.RecipeNetworkID   = 0;
        opt.FilterStringIndex = 0;
        e.Actions.push_back(opt);
        e.CustomNames.push_back("mySword");
        req.Requests.push_back(e);

        BinaryWriter w(64);
        w.WriteVarUInt32(IDItemStackRequest);
        w.WriteVarUInt(1);
        w.WriteVarInt(-3);
        w.WriteVarUInt(1);
        w.WriteUInt8(kSROptional);               // 15
        w.WriteVarUInt(0);                       // recipe_network_id（varint）
        w.WriteUInt32(0);                        // filtered_string_index（li32 定长 4 字节）
        w.WriteVarUInt(1);                       // custom_names 计数
        w.WriteStringUTF("mySword");
        CheckBytes("t28 optional + custom_names", req.Serializ(), w.vect());
    }

    // t29：ItemStackResponse(148) 解析 —— status=ok、container=hotbar(28)、slot=3、item_stack_id=0
    //      （= 该格已空，正是卸货成功后的服务端回执）。
    {
        BinaryWriter w(64);
        w.WriteVarUInt(1);                       // responses 计数
        w.WriteUInt8(0);                         // status = ok
        w.WriteVarInt(7);                        // request_id = 7
        w.WriteVarUInt(1);                       // containers 计数
        w.WriteUInt8(kContHotbar);               // slot_type = 28
        w.WriteBool(false);                      // dynamic_container_id 无值
        w.WriteVarUInt(1);                       // slots 计数
        w.WriteUInt8(3);                         // slot = 3
        w.WriteUInt8(3);                         // hotbar_slot = 3
        w.WriteUInt8(0);                         // count = 0
        w.WriteVarInt(0);                        // item_stack_id = 0（空）
        w.WriteStringUTF("");                    // custom_name
        w.WriteStringUTF("");                    // filtered_custom_name
        w.WriteVarInt(0);                        // durability_correction

        ItemStackResponse resp;
        resp.Deserializ(w.vect());
        CheckInt("t29 responses 条数", (long long)resp.Responses.size(), 1);
        CheckInt("t29 status == ok", resp.Responses.empty() ? -1 : resp.Responses[0].Status, 0);
        CheckInt("t29 request_id", resp.Responses.empty() ? -2 : resp.Responses[0].RequestID, 7);
        CheckInt("t29 containers 条数",
                 resp.Responses.empty() ? -1 : (long long)resp.Responses[0].Containers.size(), 1);
        if (!resp.Responses.empty() && !resp.Responses[0].Containers.empty()) {
            CheckInt("t29 container slot_type = hotbar",
                     resp.Responses[0].Containers[0].SlotType, kContHotbar);
            CheckInt("t29 slot 条数", (long long)resp.Responses[0].Containers[0].Slots.size(), 1);
            if (!resp.Responses[0].Containers[0].Slots.empty()) {
                CheckInt("t29 slots[0].slot", resp.Responses[0].Containers[0].Slots[0].Slot, 3);
                CheckInt("t29 slots[0].item_stack_id = 0（已空）",
                         resp.Responses[0].Containers[0].Slots[0].ItemStackID, 0);
            }
        }
    }

    // t30：status=error 时**不得**有 container 段（协议里这段只在 ok 分支）。截断也不会炸。
    {
        BinaryWriter w(16);
        w.WriteVarUInt(1);
        w.WriteUInt8(1);                         // status = error
        w.WriteVarInt(-1);                       // request_id
        ItemStackResponse resp;
        resp.Deserializ(w.vect());
        CheckInt("t30 error 仍有 1 条响应", (long long)resp.Responses.size(), 1);
        CheckInt("t30 error 无 container",
                 resp.Responses.empty() ? -1 : (long long)resp.Responses[0].Containers.size(), 0);
    }

    // t31：空包体 / 截断包 —— 只保证「不越界、不 OOM、条数为 0」，这是收包线程的底线。
    {
        ItemStackResponse resp;
        resp.Deserializ(std::vector<unsigned char>());
        CheckInt("t31 空包体 -> 0 条", (long long)resp.Responses.size(), 0);

        // 声称有 5 条响应但只给了 1 条的一半 ⇒ 只解出能解的部分，绝不死循环
        BinaryWriter w(16);
        w.WriteVarUInt(5);
        w.WriteUInt8(0);
        ItemStackResponse resp2;
        resp2.Deserializ(w.vect());
        CheckInt("t31b 截断包不死循环（<=5 条）", resp2.Responses.size() <= 5 ? 1 : 0, 1);
    }
}

int main() {
    printf("协议线格式回归测试（PlayerAction / ChangeDimension / Respawn / LoadingScreen / MovePlayer / Disconnect / 物品堆栈事务）\n");
    TestPlayerAction();
    TestChangeDimension();
    TestRespawn();
    TestLoadingScreen();
    TestMovePlayer();
    TestDisconnect();
    TestItemStackWire();
    printf(g_fail ? "\n结果：%d 项失败\n" : "\n结果：全部通过\n", g_fail);
    return g_fail ? 1 : 0;
}
