#pragma once
// 根 shim：MSVC 的 INCLUDE 只有 application\（不含子目录），
// application.cpp 需要 `#include "HostMain.h"` 才能命中 Core/HostMain.h。
#include "Core/HostMain.h"
