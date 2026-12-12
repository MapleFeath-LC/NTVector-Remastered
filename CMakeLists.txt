# ============================================================
#  Vector —— 跨平台 CMake 构建入口
# ============================================================
#  定位：application.sln（MSBuild/VS2022）仍然是 Windows 上的主构建方式，
#        本文件是**并行的可选入口**，用于 Android/Termux、Linux、macOS 等
#        没有 MSVC 的环境。两者互不干扰，改一个不用动另一个。
#
#  用法:
#    Termux:  ./build-termux.sh                 （推荐，自动装依赖 + 修复 + 构建）
#    Linux:   cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release && cmake --build build -j
#    Windows: cmake -B build -G "Visual Studio 17 2022" -A x64
#             （Windows 上如只想出 .exe，用 application.sln 更稳）
#
#  产物: build/application/Program（Windows 下为 Program.exe）
# ============================================================
cmake_minimum_required(VERSION 3.20)

# SLikeNet / zlib 内部声明了很旧的 cmake_minimum_required(VERSION 2.6)，
# CMake 4.x 拒绝 < 3.5 的策略版本，这里统一抬到 3.5 让它们能参与配置。
set(CMAKE_POLICY_VERSION_MINIMUM 3.5 CACHE STRING "" FORCE)

project(Program LANGUAGES C CXX)

# C++23 正式档：只有 MSVC 14.52+(VS18, v145) 才把 /std:c++23 当正式开关；
# VS2022 的 v143 会把 /std:c++23 当未知选项（D9002）丢掉，退回默认 C++14，
# 于是 std::filesystem / std::string_view 全部缺失。这里按工具集版本选择：
# v145+ 用 /std:c++23，v143 用 /std:c++latest（同样开启 C++23 全部特性）。
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(MSVC AND MSVC_VERSION LESS 1950)
    set(CMAKE_CXX23_STANDARD_COMPILE_OPTION "/std:c++latest")
    set(CMAKE_CXX23_EXTENSION_COMPILE_OPTION "/std:c++latest")
else()
    set(CMAKE_CXX23_STANDARD_COMPILE_OPTION "/std:c++23")
    set(CMAKE_CXX23_EXTENSION_COMPILE_OPTION "/std:c++23")
endif()
set(CMAKE_C_STANDARD 11)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# 单配置生成器（Ninja/Makefiles）下默认 Release
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE "Release" CACHE STRING "构建类型" FORCE)
endif()

# 优先使用工程内的 Find 模块（cmake/FindOpenSSL.cmake 会抢先于 CMake 自带的生效）
list(PREPEND CMAKE_MODULE_PATH "${CMAKE_SOURCE_DIR}/cmake")

# ---------------- 平台检测与编译选项 ----------------
include(cmake/Platform.cmake)

# ---------------- 第三方依赖（OpenSSL 必须早于 SLikeNet）----------------
include(cmake/FindPrebuiltDeps.cmake)

# ============================================================
#  源码编译的第三方库
# ============================================================

# zlib 1.3.1 —— 同时供 libwebsockets 复用（LWS_WITH_BUNDLED_ZLIB=OFF）
set(ZLIB_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(SKIP_INSTALL_ALL ON CACHE BOOL "" FORCE)
add_subdirectory(application/include/zlib-1.3.1 EXCLUDE_FROM_ALL)

# SLikeNet（魔改版 RakNet）—— 只要静态库，跳过示例与 DLL
set(SLIKENET_ENABLE_DLL OFF CACHE BOOL "" FORCE)
set(SLIKENET_ENABLE_SAMPLES OFF CACHE BOOL "" FORCE)
add_subdirectory(application/include/SLikeNet-master EXCLUDE_FROM_ALL)

# ============================================================
#  主程序
# ============================================================
add_subdirectory(application)
