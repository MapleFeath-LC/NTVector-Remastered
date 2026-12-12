#pragma once
// pybind11's embed.h calls PySys_SetArgvEx which is deprecated in Py3.11+.
// Suppress the C4996 deprecation warning here to keep SDL checks happy.
#if defined(_MSC_VER)
#pragma warning(disable: 4996)
#endif
#include <pybind11/pybind11.h>
#include <pybind11/embed.h>
#if defined(_MSC_VER)
#pragma warning(default: 4996)
#endif
#include "Logger.h"
