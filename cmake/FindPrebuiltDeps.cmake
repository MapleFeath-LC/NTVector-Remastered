# FindPrebuiltDeps.cmake —— 统一管理除 OpenSSL 之外的 C/C++ 依赖
#
# 依赖来源一览:
#   OpenSSL            -> cmake/BuildOpenSSL.cmake（源码构建 / Windows 回退 .lib）
#   jsoncpp            -> third_party/jsoncpp        (add_subdirectory 源码编译)
#   libwebsockets      -> third_party/libwebsockets  (add_subdirectory 源码编译)
#   libdatachannel     -> third_party/libdatachannel (add_subdirectory 源码编译,
#                          内部自带 libjuice / libsrtp / usrsctp)
#   Python 3           -> 由 application/CMakeLists.txt 用 find_package(Python3) 探测
#   NtUniSdkBase       -> Windows-only 可选预编译 .lib
#
# 注意: 本文件只负责“让第三方库变成可链接的 CMake target”，
#       主程序要链接哪些 target 由 application/CMakeLists.txt 决定。

# ============================================================
# 1. OpenSSL（必须在 SLikeNet 之前配置，SLikeNet 会 find_package(OpenSSL)）
# ============================================================
include(cmake/BuildOpenSSL.cmake)

# ============================================================
# 2. jsoncpp（源码编译）
# ============================================================
set(JSONCPP_WITH_TESTS OFF CACHE BOOL "" FORCE)
set(JSONCPP_WITH_POST_BUILD_UNITTEST OFF CACHE BOOL "" FORCE)
set(JSONCPP_WITH_PKGCONFIG_SUPPORT OFF CACHE BOOL "" FORCE)
set(JSONCPP_WITH_CMAKE_PACKAGE OFF CACHE BOOL "" FORCE)
set(BUILD_OBJECT_LIBS OFF CACHE BOOL "" FORCE)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)   # 全静态，避免 Android 上找不到 .so
set(BUILD_STATIC_LIBS ON CACHE BOOL "" FORCE)

add_subdirectory("${CMAKE_SOURCE_DIR}/third_party/jsoncpp"
                 "${CMAKE_BINARY_DIR}/third_party/jsoncpp" EXCLUDE_FROM_ALL)

if(TARGET jsoncpp_static)
    # 目标名符合预期
elseif(TARGET jsoncpp_lib)
    add_library(jsoncpp_static ALIAS jsoncpp_lib)
else()
    message(FATAL_ERROR "jsoncpp: add_subdirectory 之后找不到目标 jsoncpp_static / jsoncpp_lib")
endif()

# ============================================================
# 3. libwebsockets（源码编译，仅静态）
# ============================================================
set(LWS_WITH_STATIC ON CACHE BOOL "" FORCE)
set(LWS_WITH_SHARED OFF CACHE BOOL "" FORCE)
set(LWS_WITHOUT_TESTAPPS ON CACHE BOOL "" FORCE)
set(LWS_WITHOUT_TEST_SERVER ON CACHE BOOL "" FORCE)
set(LWS_WITHOUT_TEST_CLIENT ON CACHE BOOL "" FORCE)
set(LWS_WITHOUT_TEST_PING ON CACHE BOOL "" FORCE)
set(LWS_WITH_MINIMAL_EXAMPLES OFF CACHE BOOL "" FORCE)
set(LWS_WITH_SSL ON CACHE BOOL "" FORCE)
set(LWS_WITH_GNUTLS OFF CACHE BOOL "" FORCE)
set(LWS_WITH_MBEDTLS OFF CACHE BOOL "" FORCE)
set(LWS_SSL_CLIENT_USE_OS_CA_CERTS OFF CACHE BOOL "" FORCE)
set(LWS_WITH_BUNDLED_ZLIB OFF CACHE BOOL "" FORCE)   # 不用 lws 自带那份 zlib，避免两份实现
set(LWS_WITH_MINIZ OFF CACHE BOOL "" FORCE)
# 注意：lws 的 LWS_WITH_ZLIB 默认是 OFF，即默认完全不引入 zlib（与 Windows 预编译
# websockets_static.lib 的行为一致）。若将来需要 permessage-deflate 压缩，打开
# LWS_WITH_ZLIB 即可——下面两行已把它指向工程内的 zlib-1.3.1，避免出现两份 zlib 实现。
set(LWS_ZLIB_LIBRARIES zlibstatic CACHE STRING "" FORCE)
set(LWS_ZLIB_INCLUDE_DIRS "${CMAKE_SOURCE_DIR}/application/include/zlib-1.3.1" CACHE PATH "" FORCE)
set(DISABLE_WERROR ON CACHE BOOL "" FORCE)
set(CMAKE_POLICY_DEFAULT_CMP0077 NEW CACHE STRING "" FORCE)

add_subdirectory("${CMAKE_SOURCE_DIR}/third_party/libwebsockets"
                 "${CMAKE_BINARY_DIR}/third_party/libwebsockets" EXCLUDE_FROM_ALL)

if(NOT TARGET websockets_static)
    if(TARGET websockets)
        add_library(websockets_static ALIAS websockets)
    else()
        message(FATAL_ERROR "libwebsockets: 找不到目标 websockets_static / websockets")
    endif()
endif()

# LibWebSocketWrapper —— 全平台从源码编译，用于隔离 libwebsockets 头文件。
# WebSocketClient.h 只暴露纯虚接口，lws 的符号/宏不泄漏到主工程。
add_library(LibWebSocketWrapper STATIC
    "${CMAKE_SOURCE_DIR}/application/platform/LinuxWebSocketClient.cpp"
)
target_link_libraries(LibWebSocketWrapper PUBLIC websockets_static)
target_include_directories(LibWebSocketWrapper PRIVATE "${CMAKE_SOURCE_DIR}/application")

# ============================================================
# 4. libdatachannel（源码编译，内部含 libjuice / srtp2 / usrsctp）
# ============================================================
set(NO_MEDIA ON CACHE BOOL "" FORCE)
set(NO_WEBSOCKET ON CACHE BOOL "" FORCE)
set(NO_EXAMPLES ON CACHE BOOL "" FORCE)
set(NO_TESTS ON CACHE BOOL "" FORCE)

add_subdirectory("${CMAKE_SOURCE_DIR}/third_party/libdatachannel"
                 "${CMAKE_BINARY_DIR}/third_party/libdatachannel" EXCLUDE_FROM_ALL)

# 某些配置下 libdatachannel 会把这些内置依赖做成 ALIAS / INTERFACE，
# 这里兜底补空 target，保证主工程的链接列表无条件成立。
if(NOT TARGET juice-static)
    add_library(juice-static INTERFACE)
endif()
if(NOT TARGET srtp2)
    add_library(srtp2 INTERFACE)
endif()
if(NOT TARGET usrsctp)
    add_library(usrsctp INTERFACE)
endif()

# ---- 第三方源码自带的警告：只在它们自己的 target 上抑制 ----
# 这些告警全部来自上游代码（usrsctp 的 C4703 可能未初始化指针 / C4319 位扩展，
# libjuice 的 C4815 柔性数组成员），修改上游源码既不必要也不利于后续跟进版本，
# 因此在各自 target 上关掉对应告警号，不污染主工程构建日志。
foreach(_dep_target juice-static srtp2 usrsctp datachannel-static)
    if(TARGET ${_dep_target})
        # 上面的兜底可能把 target 建成 INTERFACE 库，INTERFACE 目标不接受 PRIVATE 编译选项。
        get_target_property(_dep_type ${_dep_target} TYPE)
        if(_dep_type STREQUAL "INTERFACE_LIBRARY")
            continue()
        endif()
        target_compile_options(${_dep_target} PRIVATE
            /wd4703   # 可能未初始化的局部指针变量（usrsctp sctp_output.c）
            /wd4319   # 将 uint32_t 扩展到 uint64_t 时为零（usrsctp sctp_usrreq.c）
            /wd4815   # 对象中的灵活数组成员将不包含任何元素（libjuice stun.c）
            /wd4244 /wd4267 /wd4133 /wd4334  # 上游 size_t/int 转换与类型兼容
        )
    endif()
endforeach()

# ============================================================
# 5. NtUniSdkBase（Windows-only，可选）
# ============================================================
option(ENABLE_NTUNISDK "启用 NtUniSdk 支付/登录集成（仅 Windows）" OFF)
if(ENABLE_NTUNISDK AND WIN32)
    if(EXISTS "${CMAKE_SOURCE_DIR}/application/NtUniSdkBase.lib")
        add_library(NtUniSdkBase STATIC IMPORTED GLOBAL)
        set_target_properties(NtUniSdkBase PROPERTIES
            IMPORTED_LOCATION "${CMAKE_SOURCE_DIR}/application/NtUniSdkBase.lib")
    else()
        message(WARNING "ENABLE_NTUNISDK=ON 但 application/NtUniSdkBase.lib 不存在，已忽略")
    endif()
endif()
