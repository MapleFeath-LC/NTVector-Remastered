#pragma once
// 根 shim：MSVC 的 INCLUDE 只含 application/ 根，不含子目录，
// 故跨目录引用 Packets/ActorDataStore.h 一律走本文件（见 09_终端UI与平铺重构.md）。
#include "Packets/ActorDataStore.h"
