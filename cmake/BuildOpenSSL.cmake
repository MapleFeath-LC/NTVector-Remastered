# BuildOpenSSL.cmake - 在 cmake configure 阶段自动从源码构建 OpenSSL
#
# 为什么不用系统 OpenSSL：
#   本工程静态链接 OpenSSL，且代码按 openssl_3.5.10 头文件编写；
#   用第三方/系统版本会出现 ABI 与符号可见性差异（尤其 Android）。
#
# 行为:
#   Windows: 需要 Perl + nmake（VS Developer Command Prompt）。
#            环境不满足（或构建失败）时回退到 application/ 自带的预编译 .lib。
#   Linux/Android/macOS: 需要 Perl + make。构建失败即 FATAL_ERROR。
#
# 产物:
#   ${CMAKE_BINARY_DIR}/_deps/openssl/   （首次构建 1~5 分钟，之后走缓存）
#   并创建 IMPORTED target: OpenSSL::SSL / OpenSSL::Crypto
#
# 缓存命中判据是 libssl 是否存在（${_OPENSSL_MARKER}），
# 删除 build/_deps 即可强制重建。

# ============================================================
#  长任务心跳：让用户区分「在编译」与「卡死」
# ============================================================
# ⚠️ 背景：本文件里的 execute_process 会**阻塞到子进程结束**，期间 CMake
#    一行输出都没有。在 WSL 的 /mnt/*（跨 Windows 文件系统挂载）上，
#    OpenSSL 全量构建要几分钟，界面完全静止 —— 用户无法判断是慢还是死锁。
#    （这已是本工程实际踩过的坑，不是理论担忧。）
#
# 做法：把一个独立的心跳脚本 cmake/_heartbeat.sh 作为包装器执行长命令；
#       它在后台每 N 秒报一次「已用时」，主命令结束后杀掉心跳。
#       脚本用文件而非内联字符串，避免在 CMake 里嵌套引号的灾难。
#
# 若心跳脚本不可用（无 sh / 文件缺失），自动退化为直接执行，功能不受影响。
# ============================================================
set(_OPENSSL_HEARTBEAT "${CMAKE_SOURCE_DIR}/cmake/_heartbeat.sh")

macro(_openssl_run_long _what _workdir _tick)
    # 宏（非 function）以便使用 ${ARGN} 之外的参数展开；_cmd 为命令及其参数
    set(_cmd ${ARGN})
    if(UNIX AND EXISTS "${_OPENSSL_HEARTBEAT}")
        execute_process(
            COMMAND sh "${_OPENSSL_HEARTBEAT}" "${_tick}" "${_what}" ${_cmd}
            WORKING_DIRECTORY "${_workdir}"
            RESULT_VARIABLE _result)
    else()
        execute_process(
            COMMAND ${_cmd}
            WORKING_DIRECTORY "${_workdir}"
            RESULT_VARIABLE _result)
    endif()
endmacro()

set(_OPENSSL_SRC "${CMAKE_SOURCE_DIR}/third_party/openssl")

if(NOT EXISTS "${_OPENSSL_SRC}/Configure")
    message(FATAL_ERROR
        "OpenSSL 源码缺失: ${_OPENSSL_SRC}\n"
        "  请确认 third_party/openssl 已随仓库一起检出/拷贝。")
endif()

set(_OPENSSL_BUILD "${CMAKE_BINARY_DIR}/_deps/openssl-build")
set(_OPENSSL_INSTALL "${CMAKE_BINARY_DIR}/_deps/openssl")

# OpenSSL 3.x 可能装到 lib/ 或 lib64/，两个位置都探测
if(WIN32)
    set(_OPENSSL_MARKER "${_OPENSSL_INSTALL}/lib/libssl.lib")
else()
    if(EXISTS "${_OPENSSL_INSTALL}/lib64/libssl.a")
        set(_OPENSSL_LIBDIR "${_OPENSSL_INSTALL}/lib64")
    else()
        set(_OPENSSL_LIBDIR "${_OPENSSL_INSTALL}/lib")
    endif()
    set(_OPENSSL_MARKER "${_OPENSSL_LIBDIR}/libssl.a")
endif()

set(_OPENSSL_BUILD_SUCCESS FALSE)

if(EXISTS "${_OPENSSL_MARKER}")
    message(STATUS "OpenSSL: 使用缓存构建 ${_OPENSSL_INSTALL}")
    set(_OPENSSL_BUILD_SUCCESS TRUE)
else()
    find_program(PERL_EXECUTABLE perl)
    if(NOT PERL_EXECUTABLE)
        if(WIN32)
            message(STATUS "OpenSSL: 未找到 Perl，将回退到 application/ 自带 .lib")
        else()
            message(FATAL_ERROR "未找到 Perl，无法从源码构建 OpenSSL。请先 pkg install perl / apt install perl。")
        endif()
    else()
        message(STATUS "========================================")
        message(STATUS "  正在从源码构建 OpenSSL（仅首次，1~5 分钟）")
        message(STATUS "========================================")

        # ⚠️⚠️ 清理策略：**只在必要时**清空构建目录。
        #     OpenSSL 的 perl Configure 在**异平台产物**存在的目录里会卡死
        #     （典型：Windows 版 libssl.lib / makefile / openssl.exe 被 build/ 带过来），
        #     表现为停在 `Using os-specific seed configuration` 之后。
        #     但**绝不能无条件清理** —— 那会让每次 configure 都重编 OpenSSL
        #     （1~5 分钟），把「仅首次」变成「每次都」。
        #
        #     判据：写入一个平台指纹文件，与当前目标不一致时才清。
        set(_OPENSSL_STAMP "${_OPENSSL_BUILD}/.platform_stamp")
        set(_OPENSSL_PLATFORM_ID
            "${CMAKE_SYSTEM_NAME}-${CMAKE_SYSTEM_PROCESSOR}-${CMAKE_SIZEOF_VOID_P}")

        set(_OPENSSL_NEED_CLEAN FALSE)
        if(EXISTS "${_OPENSSL_BUILD}")
            if(EXISTS "${_OPENSSL_STAMP}")
                file(READ "${_OPENSSL_STAMP}" _stamp_val)
                string(STRIP "${_stamp_val}" _stamp_val)
                if(NOT _stamp_val STREQUAL "${_OPENSSL_PLATFORM_ID}")
                    message(STATUS "OpenSSL: 平台指纹变化 (${_stamp_val} -> ${_OPENSSL_PLATFORM_ID})，清理重建")
                    set(_OPENSSL_NEED_CLEAN TRUE)
                endif()
            else()
                # 没有指纹 = 旧版本留下的目录（或从别的平台拷来的），无法信任
                # 但如果已有本平台产物（libssl.a），说明是可用的，不必清
                if(NOT EXISTS "${_OPENSSL_INSTALL}/lib/libssl.a"
                   AND NOT EXISTS "${_OPENSSL_INSTALL}/lib64/libssl.a")
                    message(STATUS "OpenSSL: 构建目录缺少平台指纹，清理重建")
                    set(_OPENSSL_NEED_CLEAN TRUE)
                endif()
            endif()
        endif()

        if(_OPENSSL_NEED_CLEAN)
            file(REMOVE_RECURSE "${_OPENSSL_BUILD}")
        endif()
        file(MAKE_DIRECTORY "${_OPENSSL_BUILD}")
        file(WRITE "${_OPENSSL_STAMP}" "${_OPENSSL_PLATFORM_ID}\n")

        # ---- 目标平台 ----
        if(WIN32)
            if(CMAKE_SIZEOF_VOID_P EQUAL 8)
                set(_OPENSSL_TARGET "VC-WIN64A")
            else()
                set(_OPENSSL_TARGET "VC-WIN32")
            endif()
            set(_OPENSSL_EXTRA_FLAGS "no-asm")
            set(_OPENSSL_PIC_FLAG "")
        elseif(APPLE)
            if(CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64|ARM64")
                set(_OPENSSL_TARGET "darwin64-arm64-cc")
            else()
                set(_OPENSSL_TARGET "darwin64-x86_64-cc")
            endif()
            set(_OPENSSL_EXTRA_FLAGS "")
            set(_OPENSSL_PIC_FLAG "")
        elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64|ARM64")
            set(_OPENSSL_TARGET "linux-aarch64")
            set(_OPENSSL_EXTRA_FLAGS "no-asm")   # Termux/交叉 环境下避免汇编器差异
            set(_OPENSSL_PIC_FLAG "-fPIC")
        else()
            set(_OPENSSL_TARGET "linux-x86_64")
            set(_OPENSSL_EXTRA_FLAGS "")
            set(_OPENSSL_PIC_FLAG "-fPIC")
        endif()

        # ---- Configure ----
        # ⚠️ 选项都必须是 OpenSSL `@disablables` 里的合法项（加了不认识的
        #    会被 Configure 直接拒绝）。这里用到的四个都已在 Configure 的
        #    @disablables 列表中确认过：
        #      no-shared  只出静态库（本工程静态链接）
        #      no-tests   不编测试套件
        #      no-dso     不用动态引擎加载
        #      no-apps    不编 openssl 命令行工具（省下一大坨编译时间）
        #      no-docs    不生成文档
        #    ⚠️ 注意 `no-apps` 在 Configure 里会连带禁用 tests / autoalginit
        #       （见 Configure 的 @disablables 依赖表），对我们的用法无影响。
        message(STATUS "OpenSSL: Configure (${_OPENSSL_TARGET})...")
        # Configure 通常几秒~几十秒；给 20 秒心跳，卡住时能立刻看出来。
        _openssl_run_long("OpenSSL Configure" "${_OPENSSL_BUILD}" 20
            ${PERL_EXECUTABLE} "${_OPENSSL_SRC}/Configure"
                ${_OPENSSL_TARGET}
                "--prefix=${_OPENSSL_INSTALL}"
                "--openssldir=${_OPENSSL_INSTALL}/ssl"
                no-shared no-tests no-dso no-apps no-docs
                ${_OPENSSL_EXTRA_FLAGS} ${_OPENSSL_PIC_FLAG})

        if(_result)
            if(WIN32)
                message(WARNING "OpenSSL Configure 失败，回退到 application/ 自带 .lib")
            else()
                message(FATAL_ERROR "OpenSSL Configure 失败 (exit ${_result})")
            endif()
        else()
            cmake_host_system_information(RESULT _nproc QUERY NUMBER_OF_LOGICAL_CORES)
            if(NOT _nproc OR _nproc LESS 1)
                set(_nproc 4)
            endif()
            # 允许外部覆盖并行度（内存小/共享机器时降下来）
            if(DEFINED ENV{VECTOR_OPENSSL_JOBS} AND NOT "$ENV{VECTOR_OPENSSL_JOBS}" STREQUAL "")
                set(_nproc "$ENV{VECTOR_OPENSSL_JOBS}")
            endif()

            # ---- Build ----
            # 心跳包装：每 15 秒报一次「仍在编译」，避免长安静期被误判为卡死。
            if(WIN32)
                execute_process(COMMAND nmake
                    WORKING_DIRECTORY "${_OPENSSL_BUILD}" RESULT_VARIABLE _result)
            else()
                message(STATUS "OpenSSL: 开始编译（make -j${_nproc}，首次约 1~5 分钟）...")
                _openssl_run_long("OpenSSL 编译" "${_OPENSSL_BUILD}" 15
                    make -j${_nproc})
                message(STATUS "OpenSSL: 编译结束 (rc=${_result})")
            endif()

            if(_result)
                if(WIN32)
                    message(WARNING "OpenSSL 构建失败，回退到 application/ 自带 .lib")
                else()
                    message(FATAL_ERROR "OpenSSL 构建失败 (exit ${_result})")
                endif()
            else()
                # ---- Install (只装库和头文件) ----
                if(WIN32)
                    execute_process(COMMAND nmake install_sw
                        WORKING_DIRECTORY "${_OPENSSL_BUILD}" RESULT_VARIABLE _result)
                else()
                    message(STATUS "OpenSSL: 安装（make install_sw）...")
                    _openssl_run_long("OpenSSL 安装" "${_OPENSSL_BUILD}" 15
                        make install_sw)
                endif()

                if(_result)
                    message(WARNING "OpenSSL install_sw 失败")
                else()
                    set(_OPENSSL_BUILD_SUCCESS TRUE)
                    if(NOT WIN32)
                        if(EXISTS "${_OPENSSL_INSTALL}/lib64/libssl.a")
                            set(_OPENSSL_LIBDIR "${_OPENSSL_INSTALL}/lib64")
                        else()
                            set(_OPENSSL_LIBDIR "${_OPENSSL_INSTALL}/lib")
                        endif()
                        set(_OPENSSL_MARKER "${_OPENSSL_LIBDIR}/libssl.a")
                    endif()
                    message(STATUS "OpenSSL 构建完成: ${_OPENSSL_INSTALL}")
                endif()
            endif()
        endif()
    endif()
endif()

# ============================================================
# 设置 IMPORTED targets
# ============================================================
set(APP_DIR "${CMAKE_SOURCE_DIR}/application")

if(_OPENSSL_BUILD_SUCCESS)
    set(OPENSSL_ROOT_DIR "${_OPENSSL_INSTALL}" CACHE PATH "" FORCE)
    set(OPENSSL_INCLUDE_DIR "${_OPENSSL_INSTALL}/include" CACHE PATH "" FORCE)

    if(WIN32)
        set(OPENSSL_SSL_LIBRARY   "${_OPENSSL_INSTALL}/lib/libssl.lib"    CACHE FILEPATH "" FORCE)
        set(OPENSSL_CRYPTO_LIBRARY "${_OPENSSL_INSTALL}/lib/libcrypto.lib" CACHE FILEPATH "" FORCE)
    else()
        if(EXISTS "${_OPENSSL_INSTALL}/lib64/libssl.a")
            set(_ssl_libdir "${_OPENSSL_INSTALL}/lib64")
        else()
            set(_ssl_libdir "${_OPENSSL_INSTALL}/lib")
        endif()
        set(OPENSSL_SSL_LIBRARY    "${_ssl_libdir}/libssl.a"    CACHE FILEPATH "" FORCE)
        set(OPENSSL_CRYPTO_LIBRARY "${_ssl_libdir}/libcrypto.a" CACHE FILEPATH "" FORCE)
    endif()

    set(OPENSSL_FOUND TRUE CACHE BOOL "" FORCE)
    set(OPENSSL_VERSION "3.5.1" CACHE STRING "" FORCE)
    set(OPENSSL_LIBRARIES "${OPENSSL_SSL_LIBRARY};${OPENSSL_CRYPTO_LIBRARY}" CACHE STRING "" FORCE)

    if(NOT TARGET OpenSSL::Crypto)
        add_library(OpenSSL::Crypto STATIC IMPORTED GLOBAL)
        set_target_properties(OpenSSL::Crypto PROPERTIES
            IMPORTED_LOCATION "${OPENSSL_CRYPTO_LIBRARY}"
            INTERFACE_INCLUDE_DIRECTORIES "${OPENSSL_INCLUDE_DIR}"
        )
        if(NOT WIN32)
            if(PLATFORM_ANDROID)
                target_link_libraries(OpenSSL::Crypto INTERFACE dl)
            else()
                target_link_libraries(OpenSSL::Crypto INTERFACE dl pthread)
            endif()
        endif()
    endif()
    if(NOT TARGET OpenSSL::SSL)
        add_library(OpenSSL::SSL STATIC IMPORTED GLOBAL)
        set_target_properties(OpenSSL::SSL PROPERTIES
            IMPORTED_LOCATION "${OPENSSL_SSL_LIBRARY}"
            INTERFACE_INCLUDE_DIRECTORIES "${OPENSSL_INCLUDE_DIR}"
        )
        target_link_libraries(OpenSSL::SSL INTERFACE OpenSSL::Crypto)
    endif()

elseif(WIN32 AND EXISTS "${APP_DIR}/libssl_static.lib")
    # ---------- Windows 回退: 用仓库自带的预编译静态库 ----------
    message(STATUS "OpenSSL: 使用仓库自带 .lib (application/libssl_static.lib)")

    set(OPENSSL_INCLUDE_DIR    "${APP_DIR}/include/openssl_3.5.10"       CACHE PATH     "" FORCE)
    set(OPENSSL_SSL_LIBRARY    "${APP_DIR}/libssl_static.lib"           CACHE FILEPATH "" FORCE)
    set(OPENSSL_CRYPTO_LIBRARY "${APP_DIR}/libcrypto_static.lib"        CACHE FILEPATH "" FORCE)
    set(OPENSSL_FOUND TRUE CACHE BOOL "" FORCE)
    set(OPENSSL_VERSION "3.5.1" CACHE STRING "" FORCE)
    set(OPENSSL_LIBRARIES "${OPENSSL_SSL_LIBRARY};${OPENSSL_CRYPTO_LIBRARY}" CACHE STRING "" FORCE)
    set(OPENSSL_ROOT_DIR "${OPENSSL_INCLUDE_DIR}" CACHE PATH "" FORCE)

    if(NOT TARGET OpenSSL::Crypto)
        add_library(OpenSSL::Crypto STATIC IMPORTED GLOBAL)
        set_target_properties(OpenSSL::Crypto PROPERTIES
            IMPORTED_LOCATION "${OPENSSL_CRYPTO_LIBRARY}"
            INTERFACE_INCLUDE_DIRECTORIES "${OPENSSL_INCLUDE_DIR}"
        )
    endif()
    if(NOT TARGET OpenSSL::SSL)
        add_library(OpenSSL::SSL STATIC IMPORTED GLOBAL)
        set_target_properties(OpenSSL::SSL PROPERTIES
            IMPORTED_LOCATION "${OPENSSL_SSL_LIBRARY}"
            INTERFACE_INCLUDE_DIRECTORIES "${OPENSSL_INCLUDE_DIR}"
        )
        target_link_libraries(OpenSSL::SSL INTERFACE OpenSSL::Crypto)
    endif()

else()
    message(FATAL_ERROR
        "OpenSSL 不可用。\n"
        "  Windows: 装 Perl，并在 VS Developer Command Prompt 里配置；\n"
        "           或确保 application/libssl_static.lib + libcrypto_static.lib 存在\n"
        "  Linux/Termux: pkg install perl make clang")
endif()
