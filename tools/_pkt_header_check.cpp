// 头文件集合语法自检 TU：只 include，不产出任何符号。
// 用途：把「本轮改动落在头文件里」的部分（PacketBase.h 的 ID 宏、两个包的类定义、
// ClientInstance.h 的注册表、ConnectInstance.h 的进度位）也纳入 cl /Zs 的检查范围。
//
// ⚠ include 顺序必须与真实 TU 一致，不能随手指一个先。
//   PacketBase.h 末尾有一句 `using namespace std;`；而 SLikeNet/Windows 头里
//   rpcndr.h / wtypesbase.h / objidl.h 在**全局**声明了 `typedef unsigned char byte`。
//   一旦 PacketBase.h 先被拉进来，后续 SDK 头里的 `byte` 就会与 `std::byte` 撞成
//   C2872「不明确的符号」（报在 SDK 头里，看起来像环境问题，实则是这个顺序造成的）。
//   真实 TU（ConnectInstance.h → PacketBase.h）先把 slikenet 拉完再进 PacketBase.h，
//   所以没问题。这里照抄那个顺序，避免报出一堆与本轮改动无关的假错。
#include "ClientInstance.h"      // 真实顺序：先 SLikeNet/Windows，再 PacketBase
#include "CallbackManager.h"
#include "ConnectInstance.h"
#include "PacketCommon.h"
#include "ServerboundLoadingScreen.h"
#include "SetLocalPlayerAsInitialised.h"
#include "ChunkRadiusUpdated.h"
#include "PlayStatus.h"
#include "ClientCacheStatus.h"
#include "RequestChunkRadius.h"

// ID 宏的硬约束（做成编译期断言，改坏了立刻报错）：
static_assert(IDServerboundLoadingScreen == 312, "ServerboundLoadingScreen 在 1.21.120 是 312（308 是 set_hud）");
static_assert(IDItemComponent == 162, "ItemRegistry 的 ID 是 162");
static_assert(IDSetLocalPlayerAsInitialised == 113, "SetLocalPlayerAsInitialised 的 ID 是 113");
static_assert(IDChunkRadiusUpdated == 70, "ChunkRadiusUpdated 的 ID 是 70");
static_assert(IDResourcePackStack == 7, "ResourcePackStack 的 ID 是 7");

// ServerboundLoadingScreen 的三态取值（PB/FFM 口径）。
static_assert(ServerboundLoadingScreen::LoadingScreenTypeUnknown == 0, "unknown 必须是 0");
static_assert(ServerboundLoadingScreen::LoadingScreenTypeStart == 1, "start 必须是 1");
static_assert(ServerboundLoadingScreen::LoadingScreenTypeEnd == 2, "end 必须是 2");
