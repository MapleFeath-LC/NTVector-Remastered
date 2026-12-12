#pragma once
// 根 shim：MSVC 的 INCLUDE 只有 application\（不含子目录），
// Network/ConnectInstance.cpp 需要 `#include "PyProtocolReplay.h"` 才能命中
// Python/PyProtocolReplay.h。
#include "Python/PyProtocolReplay.h"
