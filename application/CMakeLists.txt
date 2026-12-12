cmake_minimum_required(VERSION 3.20)

# ============================================================
#  Python 3 集成（跨平台）
#  工程按 Python 3.12 的 C API 编写（Windows 上由 application.vcxproj
#  链接 application/python312.lib 验证）。这里优先 find_package，
#  失败再回退到本机安装目录 / 解释器自省。
# ============================================================
# 必须 EXACT 3.12：宿主 Program.exe 与 application.vcxproj 都硬编码 python312.lib，
# 部署目录 D:\VQ 里也只有 python312.dll。不加 EXACT 时 find_package 会挑到本机更新的
# Python314，产物直接链成 python314.dll，在部署目录里跑不起来。
find_package(Python3 3.12 EXACT QUIET COMPONENTS Interpreter Development)

# ---- 回退 1: Windows 常见安装位置 ----
if((NOT Python3_INCLUDE_DIRS OR NOT Python3_LIBRARIES) AND WIN32)
    set(_PY_WIN_CANDIDATES
        "$ENV{LOCALAPPDATA}/Programs/Python/Python312"
        "$ENV{LOCALAPPDATA}/Programs/Python/Python311"
        "C:/Python312"
        "C:/Python311"
    )
    foreach(_p IN LISTS _PY_WIN_CANDIDATES)
        if(EXISTS "${_p}/include/Python.h")
            file(GLOB _py_lib "${_p}/libs/python3*.lib")
            if(_py_lib)
                list(GET _py_lib 0 _py_lib)
                set(Python3_INCLUDE_DIRS "${_p}/include")
                set(Python3_LIBRARIES    "${_py_lib}")
                set(Python3_EXECUTABLE   "${_p}/python.exe")
                message(STATUS "Python3: 回退到本机安装 ${_p}")
                break()
            endif()
        endif()
    endforeach()
endif()

# ---- 回退 2: 让解释器自己报告 include / lib（Termux、各种 Linux 发行版）----
if((NOT Python3_INCLUDE_DIRS OR NOT Python3_LIBRARIES) AND Python3_EXECUTABLE)
    execute_process(
        COMMAND "${Python3_EXECUTABLE}" -c
        "import sysconfig,sys;print(sysconfig.get_paths()['include']);print(sysconfig.get_config_var('LIBDIR') or '');print(sysconfig.get_config_var('LDLIBRARY') or sysconfig.get_config_var('LIBRARY') or '')"
        OUTPUT_VARIABLE _py_out OUTPUT_STRIP_TRAILING_WHITESPACE RESULT_VARIABLE _py_rc)
    if(NOT _py_rc)
        string(REPLACE "\r\n" "\n" _py_out "${_py_out}")
        string(REPLACE "\n" ";" _py_parts "${_py_out}")
        list(LENGTH _py_parts _py_n)
        if(_py_n GREATER_EQUAL 3)
            list(GET _py_parts 0 _py_inc)
            list(GET _py_parts 1 _py_libdir)
            list(GET _py_parts 2 _py_libname)
            if(EXISTS "${_py_inc}/Python.h")
                set(Python3_INCLUDE_DIRS "${_py_inc}")
                if(_py_libdir)
                    # Windows 的 config var 给的是 python3xx.dll，导入库是同目录的 .lib
                    if(_py_libname MATCHES "\\.dll$")
                        string(REGEX REPLACE "\\.dll$" ".lib" _py_libname "${_py_libname}")
                    endif()
                    if(EXISTS "${_py_libdir}/${_py_libname}")
                        set(Python3_LIBRARIES "${_py_libdir}/${_py_libname}")
                    endif()
                endif()
                # 某些平台（如 Termux）没有独立 libpython，符号已在解释器/进程里
                if(NOT Python3_LIBRARIES)
                    set(Python3_LIBRARIES "")
                    message(STATUS "Python3: 无独立 libpython，依赖进程内符号")
                endif()
                message(STATUS "Python3: 通过解释器自省得到 include=${_py_inc}")
            endif()
        endif()
    endif()
endif()

if(NOT Python3_INCLUDE_DIRS)
    message(FATAL_ERROR
        "找不到 Python 3 开发文件（Python.h）。\n"
        "  Termux:  pkg install python\n"
        "  Debian:  apt install python3-dev\n"
        "  Windows: cmake -DPython3_ROOT_DIR=C:/path/to/Python312")
endif()

message(STATUS "Python3 include : ${Python3_INCLUDE_DIRS}")
message(STATUS "Python3 library : ${Python3_LIBRARIES}")

# 线程库（跨平台写法；Android/Bionic 上是空实现，无害）
find_package(Threads REQUIRED)

# ============================================================
# 收集源文件
# ============================================================
file(GLOB_RECURSE APP_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/*.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/*.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/*.cc"
)
# 头文件仅用于 IDE 工程展示（不参与编译）。
# ⚠️ 必须用 GLOB_RECURSE：源码迁移到 Core/ Crypto/ Packets/ ... 子目录后，
#    非递归 GLOB 只能收到根目录的转发 shim，真实头文件一个都进不了工程。
file(GLOB_RECURSE APP_HEADERS CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/*.h"
)

# ---- 排除非源码目录 ----
# include/      第三方库源码与头文件（由各自的 add_subdirectory 目标编译）
# out/ build/   CMake 构建目录（内含 CompilerId*.c 探针，必须排除）
# .vs/ x64/     MSBuild / Visual Studio 生成物
# Program/      MSBuild 输出目录
foreach(_dir include out build .vs x64 Program)
    list(FILTER APP_SOURCES EXCLUDE REGEX "/${_dir}/")
endforeach()
list(FILTER APP_HEADERS EXCLUDE REGEX ".*/include/.*")
list(FILTER APP_HEADERS EXCLUDE REGEX ".*/out/.*")
# GLOB_RECURSE 之后，构建产物/生成目录里的头文件也要排除干净
foreach(_dir build .vs x64 Program)
    list(FILTER APP_HEADERS EXCLUDE REGEX "/${_dir}/")
endforeach()

# 非 Windows 排除 .rc 资源文件（Windows 资源编译器专用）
if(NOT WIN32)
    list(FILTER APP_SOURCES EXCLUDE REGEX ".*\\.rc$")
endif()

# NtUniSdkBase/MPayDelegate/MPayWrapper 依赖 NtUniSDK 的 Windows DLL，仅在启用时编译
if(NOT ENABLE_NTUNISDK)
    list(FILTER APP_SOURCES EXCLUDE REGEX ".*/NtUniSdkBase\\.cpp$")
    list(FILTER APP_SOURCES EXCLUDE REGEX ".*/MPayDelegate\\.cpp$")
    list(FILTER APP_SOURCES EXCLUDE REGEX ".*/MPayWrapper\\.cpp$")
endif()

# rotormodule.c 通过 #include 在 PythonRuntime.h 中编译，不能独立编译
# （独立编译会出现重复符号 / 缺少 Python 头文件的上下文）
list(FILTER APP_SOURCES EXCLUDE REGEX ".*/rotormodule\\.c$")

# NeoLib_test.cpp（42 行历史残留测试 TU，static helper 的旧拷贝，无人引用）已在第 72 轮
# 连同其唯一 include 目标（InventoryPackets 死文件组）一并删除，故此处不再需要 EXCLUDE。

# Core/Manager.{h,cpp} + 根 shim Manager.h 是整组死代码（第 66 轮确证后删除）：
#   Manager::BaseTick 非虚、零调用点、无类继承它；真实的 tick 是
#   ClientInstance::BaseTick（ClientInstance.h:124 / .cpp:141 / :242 起线程）。
#   Core/Manager.cpp 全文只有一行 #include，是空 TU。三文件已删除，此处仅留注释
#   说明（CMake 的 GLOB 已无该源；vcxproj 的三处登记也已同步移除）。

# ⚠️ platform/LinuxWebSocketClient.cpp 由 cmake/FindPrebuiltDeps.cmake 的
#    LibWebSocketWrapper 目标单独编译（用于隔离 libwebsockets 的头文件/宏，
#    避免泄漏进主工程）。GLOB_RECURSE 会把它也收进 Program，导致
#    `IWebSocketClient::Create` 在链接期重复定义（multiple definition）。
#    这里必须从主程序源里排除；主程序经 LibWebSocketWrapper 链接到该符号。
#    注意：cxa_stub.cpp 留在 Program 里（它提供的是弱符号 stub，需要参与主链接）。
list(FILTER APP_SOURCES EXCLUDE REGEX ".*/platform/LinuxWebSocketClient\\.cpp$")

list(LENGTH APP_SOURCES _n_src)
message(STATUS "主程序源文件数: ${_n_src}")

# ============================================================
# 可执行目标
# ============================================================
add_executable(Program ${APP_SOURCES} ${APP_HEADERS})

if(MSVC)
    set_target_properties(Program PROPERTIES INTERPROCEDURAL_OPTIMIZATION_RELEASE ON)
endif()

target_compile_definitions(Program PRIVATE
    OPENSSL_STATIC
    Py_ENABLE_SHARED     # 链接 python3xx 共享库（Windows .dll / Termux .so）
    PY_SSIZE_T_CLEAN     # 让 "s#" 等格式返回 Py_ssize_t，禁用 32 位截断的旧行为
    RTC_STATIC
    JUICE_STATIC
    _RAKNET_LIB
)

if(WIN32)
    target_compile_definitions(Program PRIVATE
        _CONSOLE
        _CRT_SECURE_NO_WARNINGS
        _WINSOCK_DEPRECATED_NO_WARNINGS
    )

    if(ENABLE_NTUNISDK)
        target_compile_definitions(Program PRIVATE Linker_NtUniSdk)
        # ⚠️ 这三个文件在结构化目录 Core/ 下（不是工程根）。
        #    上面的 EXCLUDE 规则用 ".*/名字\.cpp$" 与目录无关，所以仍然有效；
        #    但这里的 target_sources 是显式路径，目录变了必须跟着改。
        target_sources(Program PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/Core/NtUniSdkBase.cpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/Core/MPayDelegate.cpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/Core/MPayWrapper.cpp"
        )
    endif()
endif()

# ============================================================
# Include 路径
# OpenSSL / jsoncpp / Python / libwebsockets / libdatachannel / zlib 的头文件
# 由各自 CMake target 通过 INTERFACE_INCLUDE_DIRECTORIES 自动带过来，这里不重复列。
#
# ⚠️ 【硬约束】不要把 Core/ Crypto/ Packets/ Network/ Python/ platform/ 等子目录
#    单独加进下面这份搜索路径。
#
#    工程根 application/ 下有一批「一行转发 shim」（如 EasyUtils.h / PyRpc.h），
#    作用就是让全工程统一写 `#include "X.h"`；真身在子目录里。shim 与真身同名，
#    一旦子目录也进了搜索路径，同一个 `#include "X.h"` 在不同 TU 里会命中不同文件
#    （子目录内的 TU 先命中同目录真身，其它 TU 命中根 shim）。`#pragma once`/
#    include guard 按**文件路径**去重，两份不同内容会被当成两个头文件各自展开 ——
#    类/函数定义、内联变量、模板特化都会在 ODR 上出现两份，链接期才以难以定位的
#    重复符号或行为不一致暴露。保持「根 shim 唯一入口」是当前分层的代价与前提。
#    新增头文件请照此办理：真身进子目录 + 根下补一行 shim。
# ============================================================
target_include_directories(Program PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/platform
    ${CMAKE_CURRENT_SOURCE_DIR}/include/SLikeNet-master/Source
    # 头文件实际目录名是全小写 slikenet（Source/include/slikenet）。
    # 这里必须与实际大小写逐字一致：Android/Termux 文件系统大小写敏感。
    # ⚠️ 不要再加 `Source/include/slikenet` 本身：它里面有 `assert.h`/`string.h`/`time.h`
    # 三个与标准库同名的头，一旦进搜索路径，`slikenet/assert.h` 的 `#include <assert.h>`
    # 会解析回自己 -> "#include nested too deeply"。
    # 源码用的 `<slikenet/X.h>` 由上一行（Source/include）满足；
    # 裸 `<X.h>` 由 Source/ 下的 154 个转发头满足。
    ${CMAKE_CURRENT_SOURCE_DIR}/include/SLikeNet-master/Source/include
    ${CMAKE_CURRENT_SOURCE_DIR}/include/zlib-1.3.1
    ${CMAKE_CURRENT_SOURCE_DIR}/include/pybind11
    ${Python3_INCLUDE_DIRS}
)

# ============================================================
# 链接库
# ============================================================
target_link_libraries(Program PRIVATE
    # 工程内源码编译
    SLikeNetLibStatic
    zlibstatic

    # 第三方（来自 third_party/ 源码）
    OpenSSL::SSL
    OpenSSL::Crypto
    jsoncpp_static
    datachannel-static
    juice-static
    srtp2
    usrsctp
    websockets_static
    LibWebSocketWrapper

    # 运行时
    ${Python3_LIBRARIES}
    Threads::Threads
)

# ---- 平台特定链接 ----
if(WIN32)
    target_link_libraries(Program PRIVATE
        Ws2_32 Crypt32 advapi32 user32 gdi32 bcrypt
    )
    if(ENABLE_NTUNISDK)
        target_link_libraries(Program PRIVATE NtUniSdkBase)
    endif()
    target_sources(Program PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/Program.rc")
elseif(PLATFORM_ANDROID)
    # Bionic 已内置 dl/m/pthread，显式链接只是写法更清晰
    target_link_libraries(Program PRIVATE dl m)
elseif(APPLE)
    target_link_libraries(Program PRIVATE dl m)
else()
    target_link_libraries(Program PRIVATE pthread dl m)
endif()

# ============================================================
# 编译 / 链接选项
# ============================================================
if(MSVC)
    target_compile_options(Program PRIVATE /MP /W3)
    target_link_options(Program PRIVATE /OPT:REF /OPT:ICF)
else()
    target_compile_options(Program PRIVATE
        -fvisibility=hidden
        -fvisibility-inlines-hidden
    )
    target_link_options(Program PRIVATE
        -Wl,--exclude-libs,ALL
        -Wl,-s
    )
endif()
