# NTVector-Remastered

网易《我的世界》基岩版协议客户端（原 Vector / NTvector，本仓库为重构版）。核心用 **C++** 实现
（Windows MSVC，Release|x64，工具集 v145 / ISO C++23），内嵌 **Python 3.12.2** 作为插件运行时
（由 Python 2.7 迁移而来，插件框架为 ToolDelta）。主平台 **Windows**；Linux / Android(Termux)
的构建脚本保留但未随 Py3 迁移跟进。

三方 C/C++ 依赖随仓库自带、源码内编译，构建期**不依赖包管理器或联网**。

界面：控制台标题与头部大字均为 **NTVECTOR**（6 行字块，帧宽 102 列内居中）。

## 仓库结构

| 路径 | 内容 |
|---|---|
| `application/` | C++ 主体：`Core`（启动 / 线程 / 插件管理 / 崩溃守卫 / 控制台 UI）、`Crypto`（AES、ChaCha、Rotor、压缩、VarInt）、`NBT`、`Network`（连接与 RakNet / WebSocket / WebRTC / Tan / HTTP）、`Packets`（协议包编解码）、`Python`（解释器与内置模块）、`PythonAPI`、`platform`、`Program` |
| `cmake/` `CMakeLists.txt` | CMake 工程定义（与 `application.sln` 并存） |
| `plugins/` `scripts/` | 插件目录（每个插件一个子目录） |
| `tooldelta_framework/` | 随程序分发的 Python 框架 |
| `python_compat/` | ToolDelta 经典插件兼容层（纯 Python，见下节） |
| `plugin-dev-guide/` | 插件开发文档（含 `_shared`、`assets`） |
| `tools/` | 构建 / 打包 / 静态审计脚本（`gen_python_compat_bundle.py`、`_audit_*.py`、`_dup_block_scan.py` 等） |
| `docs/` | 仅保留 `vector-python-api-portal.html` 与 `patches/`；Markdown 文档不入库 |

> Markdown 文档（各轮审查报告、交接文档、wiki 等）只保存在本地开发目录，**不纳入版本库**。
> 仓库首页说明即本文件；协议与内部细节可看 `docs/vector-python-api-portal.html`。

## 功能

- **基岩版协议客户端**：登录 / 认证 / 包编解码 / 区块与实体状态同步 / 物品栈事务
- **多网络后端**：`SLikeNet`（RakNet fork，常规联机）、`libwebsockets`（WebSocket）、
  `libdatachannel`（WebRTC DataChannel，含 libjuice / libsrtp / usrsctp）、NetherNet（`--start_nethernet`）、
  本地联机 Tan RakNet（`--tan_lobby`）
- **内嵌 Python 3.12.2 运行时**，注册 22 个内置模块：
  `engine` `setting` `mod_log` `utility` `pkt` `packets` `nbt` `game_state` `client_instance`
  `_client` `_websocket` `_raknet` `aes` `_chacha` `rotor` `fop` `easy_utils` `neolib`
  `prism` `tools` `tooldelta` `api_errors`
- **插件热重载**：`source` 模式下每 1.5s 扫描 `scripts/`，改完保存即生效
- **加密与认证**：AES-GCM / AES-CTR / AES-ECB、ChaCha20、Rotor、ECC/ECDSA 密钥交换、Base64
- **崩溃守卫**：`crash.log` + 可选 Windows minidump（`--no-crash-dump` 可关；dump 可能含 token 等内存凭据）
- **皮肤系统**：皮肤数据解析、皮肤 / 模型文件加载与转换

## 性能要点

- **发送段缓冲池**（`Packets/PacketBuffer.h`）：封段时不再每段 `malloc` 一块新内存，而是从
  段池里取已分配对象复用容量，删除器在最后一份引用消失时把对象收回池（上限 16 块 / 64 MB）；
  池与段的生命周期用 `weak_ptr` 解耦，连接先析构也不会往已销毁的池里塞对象。
- **Python 载荷池**（`Python/PythonWrapperCallback.h`）：带 Python 监听的包原先每包
  `make_shared<const std::string>` 一次，改为池化复用（上限 64 个 / 32 MB），池常驻不析构，
  避开退出阶段 detached 线程与静态析构的顺序问题。
- **收包热路径**沿用 `thread_local` 复用包 / 解压缓冲、零拷贝 HMAC、`swap` 交替容量。
- 分配开销基准：`tools/bench_alloc_pool.cpp`（同一段数据分别走「旧写法」与「池化」的
  分配 + 复制对照，段大小与轮数可传参）。实测（MSVC /O2，本机）：64 KB 段 27.0 → 21.3 ms、
  1 KB 段 16.5 → 12.8 ms、256 B 段 34.2 → 22.4 ms（200k–400k 次），即 1.3–1.5×；
  若不计 `shared_ptr` 控制块、只比裸对象复用，同一组数据可到 8–20×（小段尤其明显）。
- **静态审计**：`tools/_audit_*.py` 覆盖协议 ID、接线、崩溃面、压缩分支、位置回推、包长度、
  vcxproj 登记等；`tools/module_logic_scan.py` 扫模块间逻辑与 GIL 阻塞，`tools/_dup_block_scan.py`
  扫跨文件重复代码块，`tools/_sync_vcxproj_filters.py` 可幂等补齐工程文件与过滤器的登记漂移。

## ToolDelta 兼容层（`python_compat/`）

宿主注册的 `tooldelta` 是 C 扩展，只提供 frame / game_utils / 事件注册等原生核心；兼容层在
`sys.meta_path` 上装一个只拦截 `tooldelta.*` 的 finder，把纯 Python 实现挂进同一命名空间，
让 `from tooldelta import Plugin, plugin_entry, Player, Chat, cfg, fmts, ...` 这类经典写法直接可用。

- 覆盖：插件框架与装饰器、`Player` / `Chat` / `GameCtrl`、`cfg` / `fmts` / `safe_json`、`timer_events`、
  `tooldelta_thread`、包事件（结构化事件 → ToolDelta 包字典）、`plugin_market` + `pip_api`、`version`
- 生命周期：C++ 在插件加载 / 全部加载完 / 卸载 / 重载时回调 `on_plugin_loading` 等钩子；
  进服事件（PlayStatus / ModEventStartUp）会补派 `on_preload` / `on_active`
- 依赖兜底：`deps.py` 挂在 `meta_path` 末尾，白名单三方库本地缺失时按插件自己的 `data_path` 安装
- 分发形态：`python_compat/`（56 个 .py）由 `tools/gen_python_compat_bundle.py` 打成 zip 编译进 exe；
  部署目录没有该文件夹时解包到 `plugin_data/cache/python_compat_<指纹>/` 再 import（单 exe 亦可运行）；
  有磁盘目录时优先用磁盘，便于调试

## 坐标口径

服务端下发的玩家网络坐标是**眼睛高度**（实测 `y = 脚下 + 1.62`）。内部状态按原样保存
（出站 `PlayerAuthInput` 必须与真实客户端一致，否则会被服务端反复校正），**对外查询统一换算成脚位**：

- `neolib.get_player_pos` / `prism.get_player_pos` / `get_pos_xyz` / `tooldelta.getPos`、`getPosXYZ`
- 玩家列表 JSON 与 `BotPosition`、`on_local_move_player` / `on_move_player` 事件、`[tp]` 日志

因此插件拿到的 y 与脚下那格方块对齐；按坐标建造、跟随、`tp` 回原位都以脚位为准。

## 构建（Windows）

```bat
build.bat
```

`build.bat` 自动定位 MSBuild（优先 VS2026 / `vswhere`，回退 VS2022），实际执行：

```bat
MSBuild application.sln /p:Configuration=Release /p:Platform=x64 /t:Build /m
```

产物：`x64\Release\Program.exe`。CMake 路线（`cmake -B build -G "Visual Studio 18 2026" -A x64`）
同样可用，产物在 `build/application/Release/Program.exe`；两条路线产物等价。

| 平台 | 要求 |
|---|---|
| Windows（主） | Visual Studio 2026（MSVC 14.52+，工具集 v145）、Python 3.12.2 dev 安装（链接 `python312.lib`） |
| Linux x86_64 / Android ARM64 | 历史脚本（`build-linux.sh` / `build-termux.sh`），未随 Py3 迁移更新 |

**构建注意**：改了头文件后 MSBuild 增量编译不会重编依赖方，必要时 touch 或删中间目录；
行为异常时优先整目录重建。

## 部署

`build_release.ps1` 生成自洽分发包（Python 运行时、`python_compat`、`scripts/`、`dist/SHA256SUMS.txt`）；
本机部署脚本 `deploy.bat` 不随仓库。运行目录形态：

```
<运行目录>/
├── Program.exe
├── python312.dll、python3.dll、vcruntime140*.dll
├── python312/            ← 裁剪后的标准库（Lib/、Lib/site-packages/、DLLs/）
├── source/               ← 框架（init.py、proton.py、redirect.py）
├── python_compat/        ← 可选：存在时优先于内嵌包
└── scripts/              ← 插件
```

## 依赖（源码内编译）

| 库 | 版本 | 接入方式 |
|---|---|---|
| Python | 3.12.2 | 链接 `python312.lib`，运行时旁置 `python312/` |
| OpenSSL | 3.5.1 | 配置期自动构建，失败回退自带 `.lib` |
| jsoncpp | 1.9.6 | `add_subdirectory` |
| libdatachannel | latest | `add_subdirectory`（libjuice / libsrtp / usrsctp） |
| libwebsockets | 4.5 | `add_subdirectory` |
| SLikeNet | 自维护 RakNet fork | `add_subdirectory` |
| zlib | 1.3.1 | `add_subdirectory` |

## 配置

- `mc.cfg`：启动配置（`room_info` 服务器地址 / 端口、`player_info` 账号 / 昵称 / token、
  `misc` 认证服 / 引擎版本 / SID、`skin_info` 皮肤与模型路径）
- `client_cfg.json`：客户端开关（`no_launch_mcp` 等）
- `skin_data.json`：皮肤数据

## 命令行

- **启动**：`--config`、`--start_nethernet`、`--do_main`、`--start_from_launcher`
- **账号 / 认证**：`--UserID`、`--DisplayName`、`--MD5Token`、`--xuid`、`--operator_name`、`--operator_uid`、`--AuthServerUrl`、`--auto_auth_input`
- **服务器**：`--ServerIP`、`--ServerPort`、`--NeteaseServerID`、`--HostNethernetId`、`--FromNethernetId`
- **本地联机**：`--tan_lobby`、`--TanJoinInfo`、`--SignalingSeedB64`、`--SignalingTicketB64`
  （查房、传输服选择、RakNet 密钥派生在启动器 `start.py` 完成；C++ 负责 Tan RakNet 登录 / 进房，再复用 NetherNet 信令）
- **版本**：`--protocol`、`--EngineVersion`、`--PatchVersion`、`--ExpandParams`
- **皮肤**：`--skin_image_path`、`--skin_model_path`、`--operator_client_data`
- **调试**：`--logger[=all|error]`（默认 `all`；`error` 仅错误类日志）、`--verbose`（VERBOSE 类高频逐包日志，
  默认关闭以免刷屏，隐含 `--logger`）、`--disout`、`--script_mcp`、`--no_request_chunk`、`--g79`、`--pause`
- **实现 / 崩溃**：`--impl=cpp|python`（默认 `cpp`：C++ 接管启动编排、插件生命周期、`--do_main` 与框架 RPC，
  因而不加载 Python 启动器）、`--no-extra-callbacks`、`--crash-log=<path>`、`--no-crash-guard`、`--no-crash-dump`
- **网络 / TLS**：HTTPS 证书校验默认关闭（兼容自签名 / 本地认证服）

## 当前状态

- C++ 底层已做过一轮系统性梳理：分层与头文件依赖收敛、收发包缓冲复用与拷贝削减、
  NBT 与容器 / 物品栈（含潜影盒 NBT）解析加固、注释统一 UTF-8 并精简、Python C-API 异常状态清理、
  `/W4` 审计（自有代码无 `strcpy` / `sprintf` / `gets`，`memcpy` 长度前置校验）
- 兼容层与 `ToolDelta` 参考实现对齐：`setAbilities` / `abilities`、`Player.getPos` 返回
  `(dimension, x, y, z)`、`version`、事件回调的 `onerr` 形态，并同步到部署目录与内嵌包
- 对外坐标统一为脚位；界面标识统一为 **NTVector**
- 构建产物以 `x64\Release\Program.exe` 为准，部署件与之一致（SHA256 校验）

## 许可

[MIT](LICENSE)，Copyright (c) 2026 **MapleFeath-LC**。中文参考译文见 [`LICENSE-zh-CN.txt`](LICENSE-zh-CN.txt)（仅供阅读，条款以英文原文为准）。

## 声明

仅供学习与研究用途，使用请遵守游戏服务条款。
