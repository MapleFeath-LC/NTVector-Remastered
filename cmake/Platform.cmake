# Platform.cmake - 平台检测与编译器选项
#
# 支持平台:
#   - Windows (MSVC)                —— 与 application.sln 双轨并存
#   - Linux x86_64 / aarch64 (GCC / Clang)
#   - Android ARM64 (Termux 原生编译, Clang, Bionic libc)
#   - macOS (AppleClang)            —— 体积未验证，仅保证配置阶段通过
#
# Android/Termux 注意事项:
#   1. Bionic libc 缺少 libutil/librt，不能链接 -lutil -lrt；pthread 已内置
#   2. 文件系统大小写敏感，SLikeNet 目录名必须与 #include 一致（见 build-termux.sh 的 fix）
#   3. Clang 新版 libc++_shared.so 缺少 __cxa_init_primary_exception 等符号，
#      由 application/platform/cxa_stub.cpp 提供弱符号 stub
#   4. 外置存储 (/sdcard, /storage) 是 FUSE，不支持符号链接，OpenSSL 无法在其上构建
#      —— 必须把工程放到 ~/ 下（build-termux.sh 会检查）

# 通用编译定义
add_compile_definitions(OPENSSL_STATIC)

# ---------------- Android / Termux 检测 ----------------
# 可手动指定: cmake -DPLATFORM_ANDROID=ON
# Termux 原生编译时 CMAKE_SYSTEM_NAME 仍是 Linux，但 libc 是 Bionic
if(NOT WIN32 AND NOT DEFINED PLATFORM_ANDROID)
    if(ANDROID OR DEFINED ENV{ANDROID_ROOT} OR DEFINED ENV{TERMUX_VERSION} OR EXISTS "/system/bin/linker64")
        set(PLATFORM_ANDROID TRUE)
    else()
        set(PLATFORM_ANDROID FALSE)
    endif()
endif()
if(PLATFORM_ANDROID)
    message(STATUS "Platform: Android/Termux (Bionic libc, no libutil/librt)")
endif()

# ---------------- 编译器选项 ----------------
if(MSVC)
    # 源码全部是 UTF-8（无 BOM）。不加 /utf-8 时 MSVC 按系统代码页（中文环境 936）解析，
    # 中文字符串里的多字节序列若末字节恰为 0x5C 就会吞掉下一行 ⇒ 行号错乱 + 语法错误。
    # MSBuild 侧（application.vcxproj）已经带 /utf-8，这里补齐 CMake 侧以保持一致。
    add_compile_options(/MP /utf-8)
    add_compile_definitions(
        _CRT_SECURE_NO_WARNINGS
        _WINSOCK_DEPRECATED_NO_WARNINGS
        _CONSOLE
        RTC_STATIC
        WIN32
    )
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreadedDLL" CACHE STRING "MSVC runtime")
elseif(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    add_compile_options(-Wall -fPIC)
    if(NOT PLATFORM_ANDROID AND NOT APPLE)
        # Bionic 内置 pthread；Apple libc++ 内置，均无需显式 -pthread
        add_compile_options(-pthread)
    endif()
endif()
