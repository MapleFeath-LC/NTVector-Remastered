# ============================================================
#  ⚠️ 本文件**没有被根 CMakeLists.txt 引用**（第 72 轮实测：全库无
#     `add_subdirectory(tools)` / `include(.../tools/CMakeLists.txt)`）。
#     根入口只有 application/ 一个子系统，因此这里登记的 add_test
#     **不会**出现在 `cmake -B build` 的测试列表里。
#
#     不贸然接进根构建的原因：本文件含 **MSVC/Windows 专属目标**
#     （raw_text_test 链 `application/jsoncpp_static.lib`，该 .lib 是 MSVC 格式，
#      MinGW/g++ 链不上；aes_frame_test 需要 OpenSSL）。加 `add_subdirectory(tools)`
#      会直接破坏 Linux / Termux / MinGW 的 cmake 构建。
#
#     本文件的实际用途：在 Windows 上按需单跑（第 72 轮实测 **10/10 目标构建
#     成功 + ctest 10/10 通过**）：
#         cmake -S tools -B build_tools -G "Visual Studio 17 2022" -A x64
#         cmake --build build_tools --config Release
#         ctest --test-dir build_tools -C Release
#     三个只被本文件引用的测试（command_request / nbt_roundtrip / player_list）
#     因此第一次真正跑起来 —— 在此之前它们**从未被执行过**（坑 ② 修复前
#     仅 md5token_len_test 一个目标编得出，其余 9 个全废）。
#     跨平台的那批测试走各自的 `tools/*_test.sh`（g++ 驱动）。
#
#  ⚠️ 三个已实测的坑（都曾让本文件「配置/构建即失败」）：
#     ① **`CMAKE_SOURCE_DIR` 不能用来定位工程根**：单跑（-S tools）时它指向
#        `tools/` 自身 ⇒ 全部 `application/...` 路径失效，报
#        `Cannot find source file .../tools/application/...`。故改用下方
#        与入口无关的 `VECTOR_ROOT`（= 本文件所在目录的父目录）。
#     ② **缺 `/utf-8`** ⇒ cl.exe 按 GBK 读 UTF-8 源码，中文注释吞换行
#        （warning C4010）导致连锁语法错误（实测 8/10 目标构建失败）。
#        真实工程 `application.vcxproj` 所有配置都带 `/utf-8`，此处已对齐。
#     ③ **本机 VS 生成器会因「大小写重复的代理变量」崩溃**：Windows 环境变量
#        大小写不敏感，但 MSBuild 的 `ProcessStartInfo.EnvironmentVariables`
#        底层是**大小写敏感**的 Hashtable ⇒ 同时存在 `https_proxy` 与
#        `HTTPS_PROXY`（本机实测确有）时抛
#        `MSB6001 / System.ArgumentException: 已添加项`，cmake 报
#        `No CMAKE_CXX_COMPILER could be found`。**先清掉重复项即可**：
#            set https_proxy= & set HTTPS_PROXY=
#            set http_proxy=  & set HTTP_PROXY=
# ============================================================

cmake_minimum_required(VERSION 3.15)

# 双入口支持：① 直接 `cmake -S tools`（本文件即顶层）；② 将来若被根目录
# `add_subdirectory(tools)` 引入（此时 project()/enable_testing() 由根负责，
# 不可重复声明）。第 72 轮实测：单跑模式下已可配置 + 构建 + 跑通全部用例。
# ⚠️ 需要 **C** 语言：stream_frames_test 要编入 zlib 的 .c 源（见该目标处说明）。
#    若将来被 add_subdirectory 引入，根工程也须 enable C，否则 zlib 编不了。
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    project(vector_tools LANGUAGES C CXX)
    enable_testing()
endif()

# 工程根 = 本文件所在目录（tools/）的父目录。**与入口方式无关**，
# 因此单跑与 add_subdirectory 两种模式下路径都正确（见上方坑 ①）。
get_filename_component(VECTOR_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/.." ABSOLUTE)

# ⚠️ 必须与真实工程 application.vcxproj 保持一致：那里所有配置都带
# `/utf-8`（AdditionalOptions）。工程源码是 **UTF-8 无 BOM + 含中文注释**，
# 不传 `/utf-8` 时 cl.exe 按本地代码页（GBK）解析 ⇒ 注释里的多字节字符
# 会把换行吞掉（warning C4010）、后续代码被当注释 ⇒ 连锁语法错误
# （第 72 轮实测：8/10 目标因此构建失败）。对应上方坑 ②。
if(MSVC)
    add_compile_options(/utf-8)
endif()

# ⚠️ 语言标准必须对齐真实工程：application.vcxproj 用 `stdcpp20`。
# CMake 默认是 C++14，此时 MSVC 的 <variant>/<string_view> 被 `_HAS_CXX17`
# 守卫掉 ⇒ `std::variant 不是 std 的成员`（实测 nbt_roundtrip_test 因此 73 个错误）。
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# 第三方头目录：与 tools/*_test.sh 里手工拼的 INCLUDE 保持同一套（脚本注释
# 明确要求「不一致会出现『检查器能编、测试编不过』」）。仅给需要工程源码的目标用。
set(VECTOR_THIRD_PARTY_INCLUDES
    "${VECTOR_ROOT}/application"
    "${VECTOR_ROOT}/application/Core"
    "${VECTOR_ROOT}/application/Crypto"
    "${VECTOR_ROOT}/application/Packets"
    "${VECTOR_ROOT}/application/include/include"
    "${VECTOR_ROOT}/application/include/SLikeNet-master/Source"
    "${VECTOR_ROOT}/application/include/openssl_3.5.10"
    "${VECTOR_ROOT}/application/include/zlib-1.3.1"
)

add_executable(nbt_roundtrip_test
    nbt_roundtrip_test.cpp
    "${VECTOR_ROOT}/application/NBT/NbtIo.cpp"
    "${VECTOR_ROOT}/application/NBT/Tag.cpp"
)
target_include_directories(nbt_roundtrip_test PRIVATE
    "${VECTOR_ROOT}/application"
)

add_executable(command_request_test
    command_request_test.cpp
    "${VECTOR_ROOT}/application/Packets/CommandRequest.cpp"
    "${VECTOR_ROOT}/application/Packets/CommandOutput.cpp"
    "${VECTOR_ROOT}/application/Packets/PacketBase.cpp"
    "${VECTOR_ROOT}/application/Crypto/BinaryReader.cpp"
    "${VECTOR_ROOT}/application/Crypto/BinaryWriter.cpp"
)
target_include_directories(command_request_test PRIVATE
    "${VECTOR_ROOT}/application"
    "${VECTOR_ROOT}/application/Core"
    "${VECTOR_ROOT}/application/Crypto"
    "${VECTOR_ROOT}/application/Packets"
)

add_test(NAME nbt_roundtrip COMMAND nbt_roundtrip_test)
add_test(NAME command_request COMMAND command_request_test)

add_executable(player_list_test
    player_list_test.cpp
    "${VECTOR_ROOT}/application/Packets/PlayerList.cpp"
    "${VECTOR_ROOT}/application/Packets/PacketBase.cpp"
    "${VECTOR_ROOT}/application/Crypto/BinaryReader.cpp"
    "${VECTOR_ROOT}/application/Crypto/BinaryWriter.cpp"
)
target_include_directories(player_list_test PRIVATE
    "${VECTOR_ROOT}/application"
    "${VECTOR_ROOT}/application/Core"
    "${VECTOR_ROOT}/application/Crypto"
    "${VECTOR_ROOT}/application/Packets"
)

add_test(NAME player_list COMMAND player_list_test)

# M16 事件优先级降序派发对照实验：纯标准库（不依赖 application/ 任何头），
# 内含独立参考模型做交叉验证，故无需链接工程源码。
add_executable(priority_order_test priority_order_test.cpp)
add_test(NAME priority_order COMMAND priority_order_test)

# M7 第 2 帧跨消息解压端到端对照：被测对象是工程真实实现
# application/Crypto/ZlibStreamCompressor.cpp（持久 deflate 流），参考模型另写
# （直接调 zlib，代码零共享）。需要 zlib 与 Logger/Params 桩，故与
# tools/stream_frames_test.sh 保持同一套源码清单。
# ⚠️ zlib 在工程里是**源码编入**（application/CMakeLists.txt 链接 zlibstatic），
#    故此处同样编 .c 源（清单与 tools/stream_frames_test.sh / inflate_bomb_test.sh
#    逐字一致；改了任一处必须同步另两处）。
set(VECTOR_ZLIB_DIR "${VECTOR_ROOT}/application/include/zlib-1.3.1")
set(VECTOR_ZLIB_SOURCES
    "${VECTOR_ZLIB_DIR}/adler32.c" "${VECTOR_ZLIB_DIR}/crc32.c"
    "${VECTOR_ZLIB_DIR}/inflate.c" "${VECTOR_ZLIB_DIR}/inftrees.c"
    "${VECTOR_ZLIB_DIR}/inffast.c" "${VECTOR_ZLIB_DIR}/deflate.c"
    "${VECTOR_ZLIB_DIR}/trees.c"   "${VECTOR_ZLIB_DIR}/zutil.c"
)
add_executable(stream_frames_test stream_frames_test.cpp
    "${VECTOR_ROOT}/application/Crypto/ZlibStreamCompressor.cpp"
    "${VECTOR_ROOT}/tools/_stream_frames_stubs.cpp"
    ${VECTOR_ZLIB_SOURCES}
)
target_include_directories(stream_frames_test PRIVATE
    ${VECTOR_THIRD_PARTY_INCLUDES}
)
target_compile_definitions(stream_frames_test PRIVATE FP_STATIC NO_GZCOMPRESS)
add_test(NAME stream_frames COMMAND stream_frames_test)

# M8 帧加密 / 校验和范围对照实验：被测对象是工程真实实现
# application/Crypto/AES_CTR.cpp（CTR 流），参考模型另写（SHA256 范围 + EVP CTR，
# 代码零共享）。需链 OpenSSL（libcrypto）—— 工程用静态库 libcrypto_static.lib。
add_executable(aes_frame_test aes_frame_test.cpp
    "${VECTOR_ROOT}/application/Crypto/AES_CTR.cpp"
)
target_include_directories(aes_frame_test PRIVATE
    ${VECTOR_THIRD_PARTY_INCLUDES}
)
target_compile_definitions(aes_frame_test PRIVATE OPENSSL_STATIC)
if(MSVC)
    target_link_libraries(aes_frame_test PRIVATE
        "${VECTOR_ROOT}/application/libcrypto_static.lib"
        ws2_32 crypt32 advapi32 user32)
else()
    target_link_libraries(aes_frame_test PRIVATE crypto)
endif()
add_test(NAME aes_frame COMMAND aes_frame_test)

# 本轮新增真缺陷（MD5Token 长度语义：engine.cpp / client_wrapper.cpp 曾写死
# std::string(MD5Token, 16)，而 y# 取到的 length 被弃用）对照实验。纯标准库
# （不依赖 application/ 任何头），内含独立 MD5 与参考动态 token 实现做交叉验证，
# 故无需链接工程源码 —— 与 priority_order_test 同类。
add_executable(md5token_len_test md5token_len_test.cpp)
add_test(NAME md5token_len COMMAND md5token_len_test)

# 本轮新增（MSPT 与 on_quit_game 事件）对照实验。纯标准库（不依赖 application/
# 任何头）：被测侧复刻 ClientInstance.cpp 的 EWMA 递推与 NeoLib.cpp 的 1000/TPS
# 换算，参考侧另写**闭式展开**与独立换算（代码零共享）—— 与 priority_order_test
# 同类，故无需链接工程源码。
add_executable(mspt_quit_test mspt_quit_test.cpp)
add_test(NAME mspt_quit COMMAND mspt_quit_test)

# rawtext JSON -> 纯文本 对照实验。被测对象是工程真实的 StringSplitUtils.h
# （ParseGameRawText，用 jsoncpp 解析），参考实现在测试文件内**自己写了一个
# 最小 JSON 扫描器**（不依赖 jsoncpp，代码零共享）。故需链 jsoncpp。
# ⚠ jsoncpp_static.lib 是 MSVC 格式，MinGW/g++ 链不上 —— 见 raw_text_test.sh。
add_executable(raw_text_test raw_text_test.cpp)
target_include_directories(raw_text_test PRIVATE
    "${VECTOR_ROOT}/application"
    "${VECTOR_ROOT}/application/include/include"
)
target_link_libraries(raw_text_test PRIVATE
    "${VECTOR_ROOT}/application/jsoncpp_static.lib")
add_test(NAME raw_text COMMAND raw_text_test)

# PacketBuffer 容量上限「真常量」契约测试（第 72 轮新增）。
# appendBatch / appendRawSegment 已随批量下发接口下线删除，缩放对照实验（small-new /
# small-old）随之移除，这里只保留真常量这一路。
add_executable(packetbuffer_cap_test packetbuffer_cap_test.cpp
    "${VECTOR_ROOT}/application/Crypto/BinaryWriter.cpp"
)
target_include_directories(packetbuffer_cap_test PRIVATE
    "${VECTOR_ROOT}/application"
    "${VECTOR_ROOT}/application/Crypto"
    "${VECTOR_ROOT}/application/Packets"
)
add_test(NAME packetbuffer_cap COMMAND packetbuffer_cap_test)

# M47 结构请求(132/133) 对照实验（第 73 轮新增）。被测对象是工程真实的
# StructureTemplateDataRequest.cpp（132 线格式）/ StructureTemplateDataResponse.cpp
# （133 线格式 + 结构 NBT 解码）；参考侧在测试文件内**另写**（手写 varint/zigzag 解码器、
# 枚举法下标表、手工拼的 133 字节流），代码零共享。
# ⚠ 源码清单必须与 tools/structure_nbt_test.sh 的 COMMON 数组逐字一致
#   （脚本另外用变异副本做阳性对照；CMake 这里只跑 real 这一路）。
add_executable(structure_nbt_test structure_nbt_test.cpp
    "${VECTOR_ROOT}/application/Packets/StructureTemplateDataRequest.cpp"
    "${VECTOR_ROOT}/application/Packets/StructureTemplateDataResponse.cpp"
    "${VECTOR_ROOT}/application/Packets/PacketBase.cpp"
    "${VECTOR_ROOT}/application/Crypto/BinaryReader.cpp"
    "${VECTOR_ROOT}/application/Crypto/BinaryWriter.cpp"
    "${VECTOR_ROOT}/application/NBT/NbtIo.cpp"
    "${VECTOR_ROOT}/application/NBT/Tag.cpp"
)
target_include_directories(structure_nbt_test PRIVATE
    "${VECTOR_ROOT}/application"
    "${VECTOR_ROOT}/application/Core"
    "${VECTOR_ROOT}/application/Crypto"
    "${VECTOR_ROOT}/application/Packets"
)
add_test(NAME structure_nbt COMMAND structure_nbt_test)

# M48 方块 NBT 写入器对照实验（第 74 轮新增）。被测对象是工程真实的
# BlockActorData.cpp（56 上报，NBT 根名必须空串）/ LecternUpdate.cpp（125）/
# PlayerToggleCrafterSlotRequest.cpp（306，定长 i32 坐标）/ StructureBlockUpdate.cpp
# （90，14 字段 settings）/ BlockNbtBuilder.cpp（JSON -> nbt::Tag 的 schema 定型）；
# 参考侧在测试文件内**另写**（独立 varint/zigzag/i32le/NBT 扫描器），代码零共享。
# ⚠ 源码清单必须与 tools/block_nbt_test.sh 的 COMMON 数组逐字一致
#   （脚本另外用 6 个变异副本做阳性对照；CMake 这里只跑 real 这一路）。
# ⚠ 需要 jsoncpp（BlockNbtBuilder.cpp 用 `#include <json/json.h>`）：与 raw_text_test
#   同口径链 MSVC 格式的 jsoncpp_static.lib（MinGW/g++ 链不上 ⇒ 跨平台走 .sh）。
add_executable(block_nbt_test block_nbt_test.cpp
    "${VECTOR_ROOT}/application/Packets/BlockActorData.cpp"
    "${VECTOR_ROOT}/application/Packets/LecternUpdate.cpp"
    "${VECTOR_ROOT}/application/Packets/PlayerToggleCrafterSlotRequest.cpp"
    "${VECTOR_ROOT}/application/Packets/StructureBlockUpdate.cpp"
    "${VECTOR_ROOT}/application/Packets/BlockNbtBuilder.cpp"
    "${VECTOR_ROOT}/application/Packets/PacketBase.cpp"
    "${VECTOR_ROOT}/application/Crypto/BinaryReader.cpp"
    "${VECTOR_ROOT}/application/Crypto/BinaryWriter.cpp"
    "${VECTOR_ROOT}/application/NBT/NbtIo.cpp"
    "${VECTOR_ROOT}/application/NBT/Tag.cpp"
)
target_include_directories(block_nbt_test PRIVATE
    "${VECTOR_ROOT}/application"
    "${VECTOR_ROOT}/application/Core"
    "${VECTOR_ROOT}/application/Crypto"
    "${VECTOR_ROOT}/application/Packets"
    "${VECTOR_ROOT}/application/include/include"
)
target_link_libraries(block_nbt_test PRIVATE
    "${VECTOR_ROOT}/application/jsoncpp_static.lib")
add_test(NAME block_nbt COMMAND block_nbt_test)

# SetActorData(39)：实体元数据编解码 + 畸形包 + ActorDataStore 累计。
# 源码清单必须与 tools/set_actor_data_test.sh 的 COMMON 数组逐字一致
#   （脚本另外用 2 个变异副本做阳性对照；CMake 这里只跑 real 这一路）。
# 需要 jsoncpp（ActorDataValue 用 Json::Value 承载复合标签）：同 block_nbt_test 口径。
add_executable(set_actor_data_test set_actor_data_test.cpp
    "${VECTOR_ROOT}/application/Packets/SetActorData.cpp"
    "${VECTOR_ROOT}/application/Packets/PacketBase.cpp"
    "${VECTOR_ROOT}/application/Crypto/BinaryReader.cpp"
    "${VECTOR_ROOT}/application/Crypto/BinaryWriter.cpp"
    "${VECTOR_ROOT}/application/NBT/NbtIo.cpp"
    "${VECTOR_ROOT}/application/NBT/Tag.cpp"
)
target_include_directories(set_actor_data_test PRIVATE
    "${VECTOR_ROOT}/application"
    "${VECTOR_ROOT}/application/Crypto"
    "${VECTOR_ROOT}/application/Packets"
    "${VECTOR_ROOT}/application/NBT"
    "${VECTOR_ROOT}/application/include/include"
)
target_link_libraries(set_actor_data_test PRIVATE
    "${VECTOR_ROOT}/application/jsoncpp_static.lib")
add_test(NAME set_actor_data COMMAND set_actor_data_test)

# 第 78 轮：NetworkNbtReader 深度上限(64)/失败信号对照。
# 纯头文件被测（Packets/NetworkNbtReader.h），仅需 jsoncpp 链接。
add_executable(network_nbt_guard_test network_nbt_guard_test.cpp)
target_include_directories(network_nbt_guard_test PRIVATE
    "${VECTOR_ROOT}/application"
    "${VECTOR_ROOT}/application/Packets"
    "${VECTOR_ROOT}/application/include/include"
)
target_link_libraries(network_nbt_guard_test PRIVATE
    "${VECTOR_ROOT}/application/jsoncpp_static.lib")
add_test(NAME network_nbt_guard COMMAND network_nbt_guard_test)

# UpdateSubChunkBlocks(172)：观察者视角的批量方块改动。
# 重点锁「position 是绝对坐标，不得叠加子区块偏移」——否则玩家刚放在机器人面前的
# 箱子/潜影盒会落到 2 倍坐标上，扫描不到，.开箱 就去开更远的旧箱子。
add_executable(update_subchunk_blocks_test update_subchunk_blocks_test.cpp
    "${VECTOR_ROOT}/application/Packets/PacketBase.cpp"
    "${VECTOR_ROOT}/application/Crypto/BinaryReader.cpp"
    "${VECTOR_ROOT}/application/Crypto/BinaryWriter.cpp"
)
target_include_directories(update_subchunk_blocks_test PRIVATE
    "${VECTOR_ROOT}/application"
    "${VECTOR_ROOT}/application/Crypto"
    "${VECTOR_ROOT}/application/Packets"
    "${VECTOR_ROOT}/application/include/include"
)
add_test(NAME update_subchunk_blocks COMMAND update_subchunk_blocks_test)

# 第 79 轮：EventWorkerPool 提交路径对照基准。被测对象是**真身**
# application/Python/EventWorkerPool.h —— A = 逐次 submit（改造前
# ProtocolBatchDispatchTask 的行为），B = 一次 submitBatch（改造后），同一驱动双跑。
# 纯标准库 + 内联 Logger 桩，不需要 Python / zlib / OpenSSL；
# winmm 由源码内 `#pragma comment(lib, "winmm.lib")` 自动链接（本机 MSVC 亦然，
# 这里显式再声明一次以备非 MSVC 工具链）。
# ⚠ 它是**基准/画像**而非断言型用例：只有「任务执行计数校验」失败才返回非零，
#   故单独登记（可用 `ctest -R event_pool_bench` 跑），不参与「改动是否破坏功能」的判定。
add_executable(event_pool_bench event_pool_bench.cpp)
target_include_directories(event_pool_bench PRIVATE
    "${VECTOR_ROOT}/application"
    "${VECTOR_ROOT}/application/Core"
)
if(MSVC)
    target_link_libraries(event_pool_bench PRIVATE winmm)
endif()
add_test(NAME event_pool_bench COMMAND event_pool_bench)

# R83：日志终端转义注入加固（Core/LogSanitize.h，纯头文件、无第三方依赖）。
add_executable(log_sanitize_test log_sanitize_test.cpp)
target_include_directories(log_sanitize_test PRIVATE "${VECTOR_ROOT}/application")
add_test(NAME log_sanitize COMMAND log_sanitize_test)

# R83 性能对照：SanitizeInPlace 在干净/带色日志上的 ns/op 与吞吐。
# 不注册 ctest（基准结果不设硬阈值），由人工按 README/报告中的命令运行。
add_executable(log_sanitize_bench log_sanitize_bench.cpp)
target_include_directories(log_sanitize_bench PRIVATE "${VECTOR_ROOT}/application")
