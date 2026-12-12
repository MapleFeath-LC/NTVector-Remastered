#pragma once
#include <stdint.h>

// 基本类型定义
/*
typedef uint8_t  _BYTE;
typedef uint16_t _WORD;
typedef uint32_t _DWORD;
typedef uint64_t _QWORD;
typedef int8_t   __int8;
typedef int16_t  __int16;
typedef int32_t  __int32;
typedef int64_t  __int64;
typedef uint8_t  unsigned __int8;
typedef uint16_t unsigned __int16;
typedef uint32_t unsigned __int32;
typedef uint64_t unsigned __int64;*/
// 循环移位宏。移位量先取模：n==0 时原写法会算 `x >> 32`（32 位）/`x >> 64`（64 位），
// 这是未定义行为（x86 上移位计数按 6/5 位截断，恰好得到正确结果，换平台/优化级别即失效）。
#define __ROL4__(x, n) (((x) << ((n) & 31)) | ((x) >> ((32 - ((n) & 31)) & 31)))
#define __ROR4__(x, n) (((x) >> ((n) & 31)) | ((x) << ((32 - ((n) & 31)) & 31)))
#define __ROL8__(x, n) (((x) << ((n) & 63)) | ((x) >> ((64 - ((n) & 63)) & 63)))
#define __ROR8__(x, n) (((x) >> ((n) & 63)) | ((x) << ((64 - ((n) & 63)) & 63)))

// 对于固定位移数的情况可以定义特定版本
#define __ROL4_1__(x)  (((x) << 1) | ((x) >> 31))
#define __ROR4_1__(x)  (((x) >> 1) | ((x) << 31))
// 64位值的高低位分离
#define LODWORD(x) ((uint32_t)((x) & 0xFFFFFFFF))
#define HIDWORD(x) ((uint32_t)(((x) >> 32) & 0xFFFFFFFF))

// 32/16 位值的高低位分离与组合
//
// 下列 5 个宏与 Windows SDK（minwindef.h）同名同义。`_WIN32` 下 SDK 必定提供它们，
// 而 SDK 头可能在本文件之前、也可能在之后被包含：
//   ① SDK 先到 -> 守卫在此处跳过，无警告；
//   ② 本文件先到 -> 守卫放行，SDK 稍后**无条件**重定义 -> MSVC C4005（报在 minwindef.h）。
// 也就是说 `#ifndef` 只能挡住 ①、挡不住 ②，所以这里整体让位给 SDK：只在非 Windows 平台补充定义。
// 在 `_WIN32` 下要用这些宏，请确保已包含 <windows.h>（`Core/VectorConsole.cpp` 即如此）。
#if !defined(_WIN32)
#ifndef LOWORD
#define LOWORD(x)  ((uint16_t)((x) & 0xFFFF))
#endif
#ifndef HIWORD
#define HIWORD(x)  ((uint16_t)(((x) >> 16) & 0xFFFF))
#endif
#ifndef LOBYTE
#define LOBYTE(x)  ((uint8_t)((x) & 0xFF))
#endif
#ifndef HIBYTE
#define HIBYTE(x)  ((uint8_t)(((x) >> 8) & 0xFF))
#endif
#ifndef MAKEWORD
#define MAKEWORD(lo, hi)   ((uint16_t)(((uint8_t)(lo)) | ((uint16_t)((uint8_t)(hi))) << 8))
#endif
#endif  // !defined(_WIN32)

// 组合宏
#define __PAIR64__(hi, lo) (((uint64_t)(hi) << 32) | (uint32_t)(lo))
#define MAKEDWORD(lo, hi)  ((uint32_t)(((uint16_t)(lo)) | ((uint32_t)((uint16_t)(hi))) << 16))
// 调用约定宏(根据编译器不同)
// MSVC 分支的自引用定义是良性的：__cdecl 等在 MSVC 是编译器关键字，展开后仍是自身。
// 非 MSVC 分支一律空定义（与上面 __thiscall 的既有处理一致）：
//   * 这些约定只对 Windows 二进制接口（网易 SDK DLL 的 vtable/回调）有意义，而用到
//     它们的 TU（NtUniSdkBase/MPayDelegate/MPayWrapper、engine.cpp 的 Linker_NtUniSdk
//     段）在 Linux/Termux 全部不参与编译（application/CMakeLists.txt 的 ENABLE_NTUNISDK 排除）；
//   * __attribute__((cdecl)) 写法在 aarch64（Termux）是 unknown attribute，
//     x86-64 上 stdcall/fastcall 触发 -Wattributes，将来一旦有非守卫代码用到即报警告。
#ifdef _MSC_VER
#define __cdecl    __cdecl
#define __stdcall  __stdcall
#define __fastcall __fastcall
#define __thiscall __thiscall
#else
#define __cdecl
#define __stdcall
#define __fastcall
#define __thiscall
#endif
// 安全转换宏
#define SAFE_CAST(type, expr) ((type)(expr))

// 带符号扩展的转换
#define SIGN_EXTEND_32(x, bits) (((int32_t)((x) << (32 - (bits)))) >> (32 - (bits)))
#define SIGN_EXTEND_64(x, bits) (((int64_t)((x) << (64 - (bits)))) >> (64 - (bits)))