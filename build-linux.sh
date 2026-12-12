#!/usr/bin/env bash
# ============================================================
# build-linux.sh —— 在 Ubuntu/Debian 上一键配置并编译 Vector
#
# 用法:
#   chmod +x build-linux.sh
#   ./build-linux.sh              # 自动修复 + 配置 + 构建（默认）
#   ./build-linux.sh deps         # 只安装 apt 依赖包
#   ./build-linux.sh fix          # 只跑跨平台自动修复 + 检查
#   ./build-linux.sh clean        # 清掉 build/ 后重建
#   ./build-linux.sh errors       # 只重跑构建并打印 error 行（过滤警告）
#   ./build-linux.sh run          # 构建完顺便跑起来（含 Python 运行时自检）
#   ./build-linux.sh -j4 build    # 手动指定并行度
#
# 环境变量:
#   VECTOR_JOBS        并行度（默认按内存自动计算）
#   VECTOR_CCACHE      1=启用 ccache（需先 apt install ccache）
#   VECTOR_QUIET       1=隐藏编译警告（只显示 error）
#   VECTOR_SKIP_PYDEPS 1=跳过 venv 里 requests/pycryptodome 的安装（网络受限时用）
#   VECTOR_VENV_DIR    venv 位置。⚠️ 工程在 /mnt/* 时**默认放到 Linux 原生路径**
#                      （如 ~/.local/share/vector-venv），因为把 Linux venv 建在
#                      跨文件系统的 /mnt/* 上会让 **Windows 无法复制/删除整个工程**。
#                      想强制放回工程内: VECTOR_VENV_DIR=.venv
#   VECTOR_PIP_TIMEOUT pip 单次请求超时秒数（默认 30）
#   VECTOR_PIP_HARD_TIMEOUT pip 整条命令的硬超时秒数（默认 180，防文件系统阻塞）
#   CC / CXX           指定编译器（默认系统 gcc / g++）
#
# 前置条件:
#   - 路径不能含空格（OpenSSL 的 perl Configure 不转义）。
# ============================================================
set -euo pipefail

# ---------- 颜色 ----------
if [[ -t 1 ]]; then
    C_RED=$'\033[31m'; C_GRN=$'\033[32m'; C_YEL=$'\033[33m'
    C_CYN=$'\033[36m'; C_DIM=$'\033[2m';  C_RST=$'\033[0m'
else
    C_RED=""; C_GRN=""; C_YEL=""; C_CYN=""; C_DIM=""; C_RST=""
fi

log()  { printf '%s[*]%s %s\n' "$C_CYN" "$C_RST" "$*"; }
ok()   { printf '%s[✓]%s %s\n' "$C_GRN" "$C_RST" "$*"; }
warn() { printf '%s[!]%s %s\n' "$C_YEL" "$C_RST" "$*"; }
err()  { printf '%s[✗]%s %s\n' "$C_RED" "$C_RST" "$*" >&2; }

# ---------- 0. 行尾自愈（CRLF -> LF）----------
# ⚠️ 本脚本常在 Windows 上编辑（VS Code / 记事本默认写 CRLF），拷到 Linux 后
#    shebang 变成 `#!/usr/bin/env bash\r`，内核会去找名为 `bash\r` 的程序：
#        /usr/bin/env: 'bash\r': No such file or directory
#    这时脚本**根本跑不起来**，所以自愈逻辑必须放在最前面，且不能依赖任何
#    「脚本已正常运行」的前提。
#
#    做法：读自身前若干字节，逐字符判定是否含 CR；含则用 tr 原地改写为 LF，
#         再 exec 重新执行自己。这是本脚本里**唯一**允许的就地写操作
#         （对象是脚本自身，不改仓库源码）。
#
#    ⚠️ 不要用 `head -c N "$self" | grep -q $'\r'` 检测：MSYS/Cygwin 的 grep
#       运行在文本模式，会**自动吞掉 \r**，导致检测永远为假（已实测）。
#       这里改用 bash 内置的字符串判断，跨平台行为一致。
_self="${BASH_SOURCE[0]}"
_has_cr=0
if [[ -r "$_self" ]]; then
    # 读 4096 字节；先存进变量再判断，避免子进程与文本模式干扰
    _head=$(head -c 4096 -- "$_self" 2>/dev/null || true)
    if [[ "$_head" == *$'\r'* ]]; then
        _has_cr=1
    fi
    unset _head
fi

if [[ $_has_cr -eq 1 ]]; then
    if command -v tr >/dev/null 2>&1; then
        printf '%s[*]%s 检测到 CRLF 行尾，正在转换为 LF 并重新执行...\n' \
            "$C_CYN" "$C_RST"
        if tr -d '\r' < "$_self" > "$_self.lftmp" 2>/dev/null \
           && mv -f "$_self.lftmp" "$_self" 2>/dev/null; then
            chmod +x "$_self" 2>/dev/null || true
            exec bash "$_self" "$@"
        fi
        rm -f "$_self.lftmp" 2>/dev/null || true
    fi
    printf '%s[!]%s 检测到 CRLF 行尾但无法自动转换（缺 tr？）。\n' "$C_YEL" "$C_RST" >&2
    printf '    请手动执行: sed -i "s/\\r$//" %s\n' "$_self" >&2
    exit 1
fi
unset _self _has_cr

PROJECT_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$PROJECT_ROOT"

# ---------- 解析 -j 参数 ----------
JOBS_OVERRIDE=""
if [[ "${1:-}" == -j* ]]; then
    JOBS_OVERRIDE="${1#-j}"
    [[ -z "$JOBS_OVERRIDE" && -n "${2:-}" ]] && { JOBS_OVERRIDE="$2"; shift; }
    shift
fi

# ---------- 路径检查 ----------
case "$PROJECT_ROOT" in
    *[[:space:]]*)
        err "工程路径含空格，OpenSSL 构建会失败: $PROJECT_ROOT"
        echo "    请移到不含空格的路径后重试。"
        exit 1
        ;;
esac

log "工程根目录: $PROJECT_ROOT"
log "系统: $(. /etc/os-release 2>/dev/null && echo "$PRETTY_NAME" || uname -sr)"

# ---------- venv 位置（⚠️ 别把 Linux venv 建在 /mnt/* 上）----------
# `python3 -m venv` 在 Linux 上生成的是 **Linux 布局**（`bin/` + `lib64/` + `pyvenv.cfg`），
# 并且会创建符号链接（`bin/python` -> 系统 python3、`lib64` -> `lib`）。
#
# 如果工程位于 WSL 的 /mnt/*（DrvFs/9p 跨 Windows 文件系统挂载），这个 venv 就落在
# Windows 能看到的目录里，而 **Windows 资源管理器无法遍历其中的符号链接**：
#   * 复制整个工程  -> 卡在 .venv，报「无法读取源文件或磁盘」
#   * 删除/改名工程 -> 报「找不到该项目」或「你需要权限来执行此操作」
#   * 删除 .venv 本身 -> 同样失败（必须用 rm -rf / PowerShell -Force 才删得掉）
# **2026-09-24 实测**：本工程就因此无法在 Windows 侧复制与改名。
#
# 因此：工程在 /mnt/* 时，venv 默认放到 **Linux 原生路径**（Windows 侧完全看不到）。
# 想改位置用 VECTOR_VENV_DIR 覆盖；想强制放回工程内就用 VECTOR_VENV_DIR=.venv。
if [[ -n "${VECTOR_VENV_DIR:-}" ]]; then
    VENV_DIR="$VECTOR_VENV_DIR"
elif [[ "$PROJECT_ROOT" == /mnt/* ]]; then
    VENV_DIR="${XDG_DATA_HOME:-$HOME/.local/share}/vector-venv"
else
    VENV_DIR="$PROJECT_ROOT/.venv"
fi
log "Python venv 位置: $VENV_DIR"

# ⚠️ 历史遗留清理提示：早期版本把 venv 建在工程根下。若检测到残留，明确告知后果。
if [[ "$VENV_DIR" != "$PROJECT_ROOT/.venv" && -e "$PROJECT_ROOT/.venv" ]]; then
    warn "检测到工程内的 .venv（Linux venv 建在了 /mnt/* 上）"
    echo "    它会让 **Windows 侧无法复制/删除/改名整个工程**（符号链接无法遍历）。"
    echo "    本脚本已改用外部 venv，这个残留可以安全删除："
    echo "        rm -rf \"$PROJECT_ROOT/.venv\""
    echo "    （若在 Windows 侧操作失败，属正常 —— 必须从 WSL / Git Bash 删）"
fi

# ---------- sudo 探测 ----------
# ⚠️ 必须用数组：`$SUDO apt ...` 这种标量展开在参数含空格/为空时会退化成
#    把整串当一个词，而且 `SUDO=""` 时若不加引号会留下一个空参数。
#    数组在 SUDO 为空时干净地展开成「零个参数」。
SUDO=()
if [[ "$(id -u)" != "0" ]]; then
    if command -v sudo >/dev/null 2>&1; then
        SUDO=(sudo)
    else
        warn "非 root 且没有 sudo，install_deps 会失败（可手动装依赖）"
    fi
fi

CMD="${1:-build}"

# ---------- 2. 安装依赖 ----------
install_deps() {
    if ! command -v apt >/dev/null 2>&1; then
        err "本脚本的 deps 只支持 apt（Ubuntu/Debian）。其它发行版请手动装："
        echo "    build-essential cmake ninja-build perl make git wget file pkg-config \\"
        echo "    python3 python3-dev python3-pip python3-venv"
        echo "    说明：openssl / clang 都不是必需的 ——"
        echo "          OpenSSL 由 third_party/openssl 源码构建；GCC 即可编译本工程。"
        exit 1
    fi
    log "安装系统依赖（apt）..."
    # ⚠️ **不装 clang**：Ubuntu 默认 GCC 完全够用（Platform.cmake 接受 Clang|GNU），
    #    而 clang 会额外拉 ~100MB。想用 clang 就自己 `apt install clang` 并
    #    用 CC=clang CXX=clang++ 调本脚本。
    # ⚠️ **不装 libssl-dev**：工程从 third_party/openssl 源码构建（≈125MB 源码已在仓库里），
    #    系统 OpenSSL 版本与代码期望的 3.5.x 不一致，装了反而可能被 find_package 抢先命中。
    # ⚠️ **不装 build-essential**：只取实际需要的 gcc/g++/make，
    #    避免顺带拉入一堆不用的工具链组件。
    ${SUDO[@]+"${SUDO[@]}"} apt update
    ${SUDO[@]+"${SUDO[@]}"} apt install -y \
        gcc g++ make \
        cmake ninja-build perl git wget file pkg-config \
        python3 python3-dev python3-pip python3-venv
    ok "系统依赖安装完成"

    log "准备 Python 侧依赖（启动器用，venv 在 $VENV_DIR）..."
    # ⚠️ 不要 `source $VENV_DIR/bin/activate`：本脚本后续的 check_toolchain /
    #    do_build 都要用**系统** python3 去自省 Python.h 与 stdlib 位置，
    #    而 venv 的 python3 报出的 include 目录指向系统头（侥幸能过），
    #    但其 sys.prefix 是 venv 目录，会让 check_python_runtime 找错 stdlib。
    #    这里只装依赖，不污染本 shell 的 PATH。
    #
    # ⚠️ 这一段**必须可跳过**（VECTOR_SKIP_PYDEPS=1）：
    #    requests / pycryptodome 只是启动器（登录流程）用，**不是编译前置**。
    #    网络不通 / 公司代理 / 镜像慢时会长时间挂在这里，不该阻断整个构建。
    if [[ "${VECTOR_SKIP_PYDEPS:-0}" == "1" ]]; then
        warn "    已跳过（VECTOR_SKIP_PYDEPS=1）。启动器可能无法登录；"
        echo "        需要时手动: python3 -m venv $VENV_DIR && $VENV_DIR/bin/pip install requests pycryptodome"
        return 0
    fi

    if [[ ! -d "$VENV_DIR" ]]; then
        log "    创建虚拟环境 $VENV_DIR ..."
        if ! python3 -m venv "$VENV_DIR"; then
            warn "    创建 venv 失败（Ubuntu 需先 apt install python3-venv）"
            echo "        这不影响编译。需要登录功能时:"
            echo "          sudo apt install python3-venv && python3 -m venv $VENV_DIR"
            return 0
        fi
    fi

    if [[ ! -x "$VENV_DIR/bin/python" ]]; then
        warn "    $VENV_DIR/bin/python 不存在，跳过 Python 侧依赖"
        return 0
    fi

    # ⚠️ **绝不 `pip install --upgrade pip`**（本脚本早期版本就是这么挂住的）：
    #    pip 升级自身时要先卸载正在运行的旧 pip，会去删/替换
    #    `site-packages/pip/` 下**当前进程正在使用的**文件。在 WSL 的 /mnt/* 
    #    （跨 Windows 文件系统挂载，DrvFs/9p）上这个 rename/unlink 会**无限阻塞**，
    #    表现为停在：
    #        Found existing installation: pip 22.0.2
    #    而且旧 pip（22.x）本来就足够装 requests / pycryptodome，没有升级的必要。
    #
    # ⚠️ 也不要给 pip 加 `>/dev/null 2>&1`：拉包可能耗时数十秒，
    #    输出被吞掉时用户看到的就是「卡住不动」。
    #
    # 用 `set +e` + 单独取 rc：装失败只影响启动器，绝不能中断构建。
    #
    # 再用 timeout 兜底（VECTOR_PIP_HARD_TIMEOUT，默认 180s）：即使遇到
    # 其它未预料到的文件系统阻塞，也不会让 deps 永久挂住。
    local _to=()
    if command -v timeout >/dev/null 2>&1; then
        _to=(timeout "${VECTOR_PIP_HARD_TIMEOUT:-180}")
    fi

    set +e
    "${_to[@]+"${_to[@]}"}" "$VENV_DIR/bin/python" -m pip install \
        --timeout "${VECTOR_PIP_TIMEOUT:-30}" --retries 2 \
        requests pycryptodome
    local pip_rc=$?
    set -e

    if [[ $pip_rc -eq 124 ]]; then
        warn "    pip 超时（${VECTOR_PIP_HARD_TIMEOUT:-180}s）—— 不影响编译，但启动器将无法登录"
        echo "        若因 WSL /mnt/* 文件系统慢，建议把工程放到 Linux 原生路径（如 ~/Vector）再试"
        echo "        或先跳过: VECTOR_SKIP_PYDEPS=1 ./build-linux.sh"
    elif [[ $pip_rc -ne 0 ]]; then
        warn "    pip 安装失败（exit $pip_rc）—— 不影响编译，但启动器将无法登录"
        echo "        可稍后手动重试: $VENV_DIR/bin/python -m pip install requests pycryptodome"
        echo "        网络受限可换镜像: -i https://pypi.tuna.tsinghua.edu.cn/simple"
    else
        ok "Python 侧依赖处理完成（运行前请先 source $VENV_DIR/bin/activate）"
    fi
}

# 构建前确认关键工具齐备
check_toolchain() {
    # ⚠️ 这里**不再要求 clang**：Ubuntu 默认就是 GCC，而 Platform.cmake 同时支持
    #    `CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU"`，两个都能编。
    #    deps 装 clang 只是提供一个选择，不应该成为硬性前置。
    local missing=() t
    for t in cmake ninja perl make cc c++ pkg-config; do
        command -v "$t" >/dev/null 2>&1 || missing+=("$t")
    done
    # cc/c++ 是 gcc/g++ 的通用别名；若发行版没提供，退回检查具体编译器名
    if [[ " ${missing[*]} " == *" cc "* ]]; then
        command -v gcc >/dev/null 2>&1 || command -v clang >/dev/null 2>&1 || missing+=("gcc-or-clang")
    fi
    if [[ ${#missing[@]} -gt 0 ]]; then
        err "缺少构建工具: ${missing[*]}"
        echo "    请先执行: $0 deps"
        exit 1
    fi

    if ! command -v python3 >/dev/null 2>&1; then
        err "缺少 python3，请执行: $0 deps"
        exit 1
    fi
    local pyinc
    pyinc="$(python3 -c 'import sysconfig;print(sysconfig.get_paths()["include"])' 2>/dev/null || true)"
    if [[ -z "$pyinc" || ! -f "$pyinc/Python.h" ]]; then
        err "找不到 Python.h（python3 给出: ${pyinc:-<空>}）"
        echo "    请执行: sudo apt install python3-dev"
        exit 1
    fi

    # ⚠️ 工程**从源码构建 OpenSSL**（cmake/BuildOpenSSL.cmake，源码在 third_party/openssl），
    #    所以 libssl-dev 不是必需项。这里降级为提示：
    #      - 有 third_party/openssl/Configure  -> 一定会走源码构建，不必检查系统头
    #      - 没有源码                          -> 才需要系统 OpenSSL 兜底
    if [[ ! -f third_party/openssl/Configure ]]; then
        if [[ ! -f /usr/include/openssl/ssl.h ]] \
        && [[ ! -f /usr/include/x86_64-linux-gnu/openssl/ssl.h ]]; then
            err "third_party/openssl 源码缺失，且系统也没有 openssl/ssl.h"
            echo "    请执行: sudo apt install libssl-dev"
            exit 1
        fi
        warn "third_party/openssl 源码缺失，将依赖系统 OpenSSL（版本可能与代码期望的 3.5.x 不一致）"
    fi
}

# ============================================================
# 3. 跨平台自动修复（Linux 与 Android 同为大小写敏感 + LP64）
# ============================================================
apply_fixes() {
    log "跨平台自动修复..."
    local fixed=0 bad=0

    # ---------- 3.1 include 大小写 ----------
    local slike_dir="application/include/SLikeNet-master"
    if [[ -d "$slike_dir" ]]; then
        if [[ ! -d "$slike_dir/Source/include/slikenet" ]]; then
            warn "    找不到目录 $slike_dir/Source/include/slikenet"
            bad=1
        fi

        # ⚠️ 这里**只扫描、不改写**。
        #    历史上这里跑 `sed -i 's|SLikeNet/|slikenet/|g'` 就地改源码：虽然幂等
        #    （改完就再也匹配不到），但本工程**没有版本控制**，任何自动改写都不可回退，
        #    而且会让人分不清「源码本来是对的」还是「被脚本改过的」。
        #    大小写平台差异是**代码缺陷**，应当由人显式修一次，之后永久正确。
        # ⚠️ 源码已迁入子目录（Core/ Crypto/ Network/ Packets/ Python/ ...），
        #    原来不递归的 `application/*.cpp application/*.h` 会**静默扫不到任何东西**，
        #    这个护栏就失效了。改成递归 grep，并用 --exclude-dir=include 避开
        #    include/ 下第三方库里的同名目录串（那部分由 $slike_dir/Source 单独扫）。
        if grep -rq 'SLikeNet/' "$slike_dir/Source" 2>/dev/null \
           || grep -rq --include='*.cpp' --include='*.h' --include='*.c' --exclude-dir=include \
                     'SLikeNet/' application/ 2>/dev/null; then
            warn "    发现 SLikeNet/ 大小写错误（Linux 大小写敏感，会导致 file not found）："
            { grep -rn 'SLikeNet/' "$slike_dir/Source" 2>/dev/null
              grep -rn --include='*.cpp' --include='*.h' --include='*.c' --exclude-dir=include \
                   'SLikeNet/' application/ 2>/dev/null
            } | head -20 | sed 's/^/        /'
            echo "        修复: 将这些 include 里的 SLikeNet/ 改为 slikenet/"
            echo "        （本脚本不会自动改写源码 —— 工程无版本控制，改动不可回退）"
            bad=1
        else
            ok "    SLikeNet 大小写 OK（全小写 slikenet/）"
        fi
    else
        warn "    找不到 $slike_dir"
        bad=1
    fi

    if grep -q 'Source/include/SLikeNet' application/CMakeLists.txt 2>/dev/null; then
        warn "    application/CMakeLists.txt 引用 Source/include/SLikeNet（大写）"
        bad=1
    fi

    # ---------- 3.1e 危险的 Source/include/slikenet 包含路径（只扫描）----------
    # ⚠️ 绝不能把 Source/include/slikenet 加进 -I：
    #    slikenet/assert.h 的 `#include <assert.h>` 会解析回它自己，
    #    导致嵌套深度 200 的报错（MEMORY 里记为「大小写是头号杀手」之一）。
    #    历史上这里会就地删掉该行；同样因为**无版本控制**，改为只报告。
    if [[ -f application/CMakeLists.txt ]]; then
        if grep -qE '^[[:space:]]*\$\{CMAKE_CURRENT_SOURCE_DIR\}/include/SLikeNet-master/Source/include/slikenet[[:space:]]*$' \
             application/CMakeLists.txt; then
            warn "    application/CMakeLists.txt 含危险包含路径 Source/include/slikenet："
            grep -nE '^[[:space:]]*\$\{CMAKE_CURRENT_SOURCE_DIR\}/include/SLikeNet-master/Source/include/slikenet[[:space:]]*$' \
                application/CMakeLists.txt | sed 's/^/        /'
            echo "        必须删除该行：slikenet/assert.h 的 #include <assert.h> 会解析回自身，"
            echo "        造成嵌套深度 200 的编译错误。"
            echo "        （本脚本不会自动改写源码 —— 工程无版本控制，改动不可回退）"
            bad=1
        else
            ok "    Source/include/slikenet 未出现在包含路径中 OK"
        fi
    fi

    # ---------- 3.2 THREAD_PRIORITY_* 检查（只检查，不改源码）----------
    log "    检查 THREAD_PRIORITY_* 的守卫 ..."
    local tp_bad
    tp_bad=$(python3 - <<'PYEOF'
import re, sys, pathlib
bad = []
for p in sorted(pathlib.Path("application").rglob("*")):
    if p.suffix not in (".cpp", ".h") or "include" in p.parts:
        continue
    try:
        lines = p.read_text(encoding="utf-8", errors="replace").splitlines()
    except Exception:
        continue
    depth = 0
    for i, ln in enumerate(lines, 1):
        s = ln.strip()
        if re.match(r"^#\s*if", s):
            if "_WIN32" in s:
                depth += 1
        elif re.match(r"^#\s*endif", s) and depth:
            depth -= 1
        if re.search(r"\bTHREAD_PRIORITY_\w+", ln) and not s.startswith("//"):
            if depth == 0:
                bad.append(f"{p}:{i}: {s[:80]}")
for b in bad[:10]:
    print(b)
sys.exit(1 if bad else 0)
PYEOF
) && ok "    THREAD_PRIORITY_* 全部在 _WIN32 守卫内" \
  || { warn "    以下 THREAD_PRIORITY_* 不在 #ifdef _WIN32 内，Linux 会编译失败："; \
       echo "$tp_bad" | sed 's/^/        /'; bad=1; }

        # ---------- 3.3 windows.h 守卫检查 ----------
    # ⚠️ 早期版本这里用 awk 就地给 `#include <windows.h>` 包一层 #ifdef _WIN32，
    #    属**破坏性且不幂等**的做法：
    #      1) 仓库里所有裸 `#include <windows.h>` **本来就已在 #ifdef _WIN32 内**
    #         （application.cpp:57 / PythonRuntime.cpp:4 的上一行就是 #ifdef _WIN32），
    #         再包一层会变成嵌套两层，且每跑一次脚本就多嵌套一层；
    #      2) 会在 #ifdef 内插注释 `// _WIN32`，与 Windows 版本源码不一致，
    #         而本仓库**无 VCS**，改了回不去。
    #    现改为只扫描报告：真正裸露（不在 _WIN32 守卫内）的才提示人工处理。
    local winh_bad
    winh_bad=$(python3 - <<'PYEOF'
import re, sys, pathlib
bad = []
for p in sorted(pathlib.Path("application").rglob("*")):
    if p.suffix not in (".cpp", ".h", ".c") or "include" in p.parts:
        continue
    try:
        lines = p.read_text(encoding="utf-8", errors="replace").splitlines()
    except Exception:
        continue
    depth = 0
    for i, ln in enumerate(lines, 1):
        s = ln.strip()
        if re.match(r"^#\s*if", s):
            if "_WIN32" in s:
                depth += 1
        elif re.match(r"^#\s*endif", s) and depth:
            depth -= 1
        if re.match(r"^#\s*include\s*<\s*windows\.h\s*>", s) and depth == 0:
            bad.append(f"{p}:{i}: {s[:80]}")
for b in bad[:10]:
    print(b)
sys.exit(1 if bad else 0)
PYEOF
) && ok "    windows.h 全部已在 _WIN32 守卫内" \
  || { warn "    以下 windows.h 不在 #ifdef _WIN32 内，Linux 会报 file not found："; \
       echo "$winh_bad" | sed 's/^/        /'; bad=1; }

    # ---------- 3.3b __int64 / unsigned __int64 兼容（Linux 上未定义）----------
    # `__int64` 是 MSVC 关键字，Clang/GCC 在 Windows 目标下认它，在 Linux 下**不认**。
    # 工程内大量协议结构体使用 `__int64` / `unsigned __int64`
    # （StartGame.h、MovePlayer.h、TickSync.h、BinaryWriter.h、ClientInstance.h ...）。
    # 正确做法是在 application/platform/PlatformCompat.h 里定义（该头已有 `#define __int64 long long`
    # 的非 MSVC 分支），但**前提是各 TU 真的包含了它** —— 所以这里扫描使用点，
    # 确认每个文件都能通过包含链拿到该宏。
    local i64_bad
    i64_bad=$(python3 - <<'PYEOF'
import re, sys, pathlib

root = pathlib.Path("application")
inc_re = re.compile(r'^\s*#\s*include\s*[<"]([^>"]+)[>"]')

# 第三方 / vendor 头：它们各自有平台分支（httplib.h 走 #ifdef _WIN32；
# sysdep.h / ida_macros.h 是 IDA SDK 头，用 __int64 是**定义 typedef** 而非使用），
# 不参与本工程的编译单元，跳过以免误报。
SKIP = {"httplib.h", "sysdep.h", "ida_macros.h", "httplib.cc"}

def walk_hdr(cur, seen):
    """递归收集本工程内的相对头包含闭包"""
    if cur in seen:
        return set()
    seen.add(cur)
    out = set()
    try:
        txt = cur.read_text(encoding="utf-8", errors="replace")
    except Exception:
        return out
    for ln in txt.splitlines():
        m = inc_re.match(ln)
        if not m:
            continue
        name = m.group(1)
        cand = (root / name) if name.startswith("platform/") else (cur.parent / name)
        if cand.suffix in (".h", ".hpp") and cand.exists():
            out.add(cand.resolve())
            out |= walk_hdr(cand, seen)
    return out

srcs = [p for p in sorted(root.rglob("*"))
        if p.suffix in (".cpp", ".h", ".c")
        and "include" not in p.parts
        and p.name not in SKIP]

# 定义了 __int64 宏的头（PlatformCompat.h 的非 MSVC 分支）
define_heads = set()
for p in srcs:
    if re.search(r'#\s*define\s+__int64\b',
                 p.read_text(encoding="utf-8", errors="replace")):
        define_heads.add(p.resolve())

if not define_heads:
    print("NO-DEFINE-HEAD: application/platform/PlatformCompat.h 里没有 `#define __int64 long long`")
    sys.exit(1)

bad = []
for p in srcs:
    txt = p.read_text(encoding="utf-8", errors="replace")
    # 只关心「使用」而非「定义」：排除 #define / typedef 行
    uses = [ln for ln in txt.splitlines()
            if re.search(r'\b__int64\b', ln)
            and not re.match(r'\s*#\s*define\b', ln)
            and not re.match(r'\s*typedef\b', ln)]
    if not uses:
        continue
    closure = walk_hdr(p, set())
    closure.add(p.resolve())
    if closure & define_heads:
        continue
    bad.append(f"{p}:{len(uses)} 处")

for b in bad[:12]:
    print(b)
sys.exit(1 if bad else 0)
PYEOF
) && ok "    __int64 使用点均可通过包含链拿到兼容定义" \
  || { warn "    以下文件用了 __int64 但拿不到兼容定义（Linux 会编译失败）："; \
       echo "$i64_bad" | sed 's/^/        /'; bad=1; }

    # ---------- 3.3c 类内「成员名 == 类型名」导致的 GCC 硬错误 ----------
    # ⚠️ GCC 13+ 把类作用域内的「名字含义改变」直接判为 **error**（MSVC 只警告、
    #    旧 GCC 静默），最典型写法：
    #        enum InputMode { ... };
    #        struct P { InputMode InputMode = UNDEFINED; };
    #    报错文本：
    #        error: declaration of 'InputMode P::InputMode'
    #               changes meaning of 'InputMode' [-Wchanges-meaning]
    #    ⇒ Windows 编得过、Linux 编不过，且**必须**在编译前发现（否则白跑一整轮）。
    #    修法：把成员名改成小驼峰（inputMode）—— 只动 C++ 标识符，线格式与协议类型名都不受影响。
    #
    #    ⚠️ 两条**必须排除**的近似写法（它们不触发该诊断，报了就是误报）：
    #      · `std::mutex mutex;`      —— 类型带 `::` 限定，未使用外层裸名
    #      · `struct ucred ucred;`    —— 罗列式说明符走 tag 查找（httplib.cc 里就有）
    local cm_bad
    cm_bad=$(python3 - <<'PYEOF'
import re, sys, pathlib

KW = {"return","if","else","for","while","switch","case","break","continue","do","goto",
      "using","typedef","template","typename","friend","operator","sizeof","new","delete",
      "throw","try","catch","public","private","protected","static_assert","namespace",
      "const","volatile"}
ELAB = {"struct","class","enum","union"}
QUAL = {"static","const","constexpr","mutable","inline","virtual","extern"}
decl_re = re.compile(r"^([A-Za-z_][\w:<>,\s\*&]*?)\s+([A-Za-z_]\w*)\s*(?:=|;|\{|\[|\()")

def strip_line(raw):
    out, i, n, q = [], 0, len(raw), None
    while i < n:
        c = raw[i]
        if q:
            if c == "\\": i += 2; continue
            if c == q: q = None
            i += 1; continue
        if c in "\"'": q = c; i += 1; continue
        if c == "/" and i + 1 < n and raw[i+1] == "/": break
        out.append(c); i += 1
    return "".join(out)

root = pathlib.Path("application")
if not root.exists():
    sys.exit(0)
hits, seen = [], set()
for p in sorted(root.rglob("*")):
    if p.suffix not in (".h",".hpp",".hxx",".cpp",".cc",".cxx",".c"):
        continue
    if "include" in p.parts:          # 第三方 / vendor 头不查
        continue
    try:
        lines = p.read_text(encoding="utf-8", errors="replace").splitlines()
    except Exception:
        continue
    for i, raw in enumerate(lines, 1):
        s = strip_line(raw).strip()
        if not s or s.startswith("#"):
            continue
        # 必须按 { } ; 切段：一行式 `struct P { InputMode InputMode = X; };`
        # 整行会被 `struct P {` 抢先匹配成罗列式而漏报
        for seg in [s] + [x.strip() for x in re.split(r"[{};]", s)]:
            if not seg:
                continue
            m = decl_re.match(seg)
            if not m:
                continue
            typ, name = m.group(1).strip(), m.group(2)
            if name in KW or typ in KW:
                continue
            if any(typ.startswith(q + " ") for q in QUAL):
                typ = typ.split(None, 1)[1].strip()
                if not typ:
                    continue
            if typ.split()[0] in ELAB or "::" in typ:
                continue
            tail = re.split(r"[\s\*&]+", typ.replace("<", " ").replace(">", " "))
            if tail and tail[-1] == name:
                key = (str(p).replace("\\", "/"), i, name)
                if key in seen:
                    continue
                seen.add(key)
                hits.append("%s:%d: %s" % (key[0], i, seg[:100]))

for h in hits[:12]:
    print(h)
sys.exit(1 if hits else 0)
PYEOF
) && ok "    类内成员名 / 类型名无重名（GCC 的 changes meaning 不会触发）" \
  || { warn "    以下位置「成员名与类型名同名」，GCC 13 会报 error 导致构建失败："; \
       echo "$cm_bad" | sed 's/^/        /'; \
       echo "        修法：把成员名改成小驼峰（如 InputMode -> inputMode），"; \
       echo "        并同步改所有使用点（grep -rn '\.InputMode\\|->InputMode' application/）"; \
       bad=1; }

    # ---------- 3.3d 非 Windows 路径用了 C++20 库特性（std::atomic_ref 等）----------
    # ⚠️ 本工程两条通道的标准不同：
    #      · application.sln / vcxproj —— MSVC 允许 `std::atomic_ref`（C++20）即使
    #        没开 /std:c++20，因为旧版 MSVC 的 <atomic> 无条件提供它；
    #      · CMake（CMakeLists.txt: `CMAKE_CXX_STANDARD 17`）—— libstdc++/libc++
    #        在 `__cplusplus == 201703L` 下**不**提供，直接报
    #            error: 'atomic_ref' is not a member of 'std'
    #     ⇒ 典型「Windows 编得过、Linux 编不过」。
    #     实测踩点：Network/ConnectInstance.cpp sampleLinkReport() 用
    #     `std::atomic_ref<uint64_t>(m_sendnum).load(...)` 做诊断量宽松读。
    #
    #     判据（两种写法都报）：
    #       a) `std::atomic_ref<...>( ... )` / `std::span` 等**带 std:: 限定**的库符号；
    #       b) 文件里 `#include <atomic>` 且有 `atomic_ref<` 的裸名写法（`using std::atomic_ref;`）。
    #     ⚠️ **不**报裸标识符 `span` 之类 —— 它就是普通局部变量名（实测 NeoLib.cpp:3356
    #        `const double span = ...;` 是假阳性），报了就淹没真问题。
    #     ⚠️ 剥掉注释 / 字符串后再匹配（本工程有「std::atomic_ref」字样出现在注释里的情况）。
    local c20_bad
    c20_bad=$(python3 - <<'PYEOF'
import re, sys, pathlib

# C++17 下 libstdc++/libc++ 明确缺失的 C++20 库符号（只列已确认缺失的）
C20 = ("atomic_ref", "jthread", "stop_token", "span", "bit_cast", "byteswap",
       "assume_aligned", "latch", "barrier", "source_location", "ssize",
       "ispanstream", "ospstream", "to_chars_result", "from_chars_result")

root = pathlib.Path("application")
if not root.exists():
    sys.exit(0)

def strip_code(txt):
    """剥掉 // 与 /* */ 注释、以及字符串/字符字面量"""
    out, i, n = [], 0, len(txt)
    while i < n:
        c = txt[i]
        if c == "/" and i + 1 < n and txt[i+1] == "/":
            j = txt.find("\n", i); i = n if j < 0 else j; continue
        if c == "/" and i + 1 < n and txt[i+1] == "*":
            j = txt.find("*/", i + 2); i = n if j < 0 else j + 2; continue
        if c == '"':
            j = i + 1
            while j < n and txt[j] != '"':
                j += 2 if txt[j] == "\\" else 1
            i = j + 1; continue
        if c == "'":
            j = i + 1
            while j < n and txt[j] != "'":
                j += 2 if txt[j] == "\\" else 1
            i = j + 1; continue
        out.append(c); i += 1
    return "".join(out)

std_re = re.compile(r"\bstd::(" + "|".join(C20) + r")\b")
# ⚠️ 裸名写法：必须有 `using std::X;` 之类的声明才可能省掉 std::，否则就是普通标识符。
#    这里只针对 atomic_ref 单独判（它是本次实测踩到的那个），且要求附近有
#    `<atomic>` 头 + 一个 `using std::atomic_ref` 声明，避免把 `a < 16` 这种
#    比较表达式误判（实测：写错成 "|".join("atomic_ref",) 会退化成单字符交替，
#    匹配一切字母）。
bare_atomic_ref = re.compile(r"(?<![\w:])atomic_ref\s*<")
using_atomic_ref = re.compile(r"\busing\s+std::atomic_ref\s*;")

hits, seen = [], set()
for p in sorted(root.rglob("*")):
    if p.suffix not in (".h", ".hpp", ".hxx", ".cpp", ".cc", ".cxx", ".c"):
        continue
    if "include" in p.parts or "platform" in p.parts:   # 第三方 / 平台兼容层不查
        continue
    try:
        raw = p.read_text(encoding="utf-8", errors="replace")
    except Exception:
        continue
    code = strip_code(raw)
    cand = []
    for m in std_re.finditer(code):          # a) std:: 限定（`using std::X;` 声明行不算使用）
        ln_start = code.rfind("\n", 0, m.start()) + 1
        ln_end = code.find("\n", m.start())
        ln_txt = code[ln_start:ln_end if ln_end >= 0 else len(code)].strip()
        if re.match(r'using\s+std::', ln_txt):
            continue
        cand.append((m.start(), m.group(1)))
    # b) 裸名 atomic_ref：仅当文件同时有 <atomic> 头 **且** using std::atomic_ref 时才报
    if re.search(r'#\s*include\s*<\s*atomic\s*>', code) and using_atomic_ref.search(code):
        for m in bare_atomic_ref.finditer(code):
            cand.append((m.start(), "atomic_ref"))
    for pos, name in cand:
        line = code[:pos].count("\n") + 1
        key = (str(p).replace("\\", "/"), line, name)
        if key in seen:
            continue
        seen.add(key)
        hits.append("%s:%d: %s" % (key[0], line, name))

for h in hits[:12]:
    print(h)
sys.exit(1 if hits else 0)
PYEOF
) && ok "    非 Windows 源码未使用 C++20 库特性（C++17 可编）" \
  || { warn "    以下位置使用了 C++20 库特性，而 CMake 按 C++17 编译（Linux/Termux 必失败）："; \
       echo "$c20_bad" | sed 's/^/        /'; \
       echo "        修法：改成 C++17 等价写法（如 std::atomic_ref 换 std::atomic 成员），"; \
       echo "        或在 CMakeLists.txt 把 CMAKE_CXX_STANDARD 提到 20（影响全工程，慎用）。"; \
       bad=1; }

    # ---------- 3.4 CMake 里 Windows 硬编码路径 ----------
    if grep -qE 'C:/(Users|Python)' CMakeLists.txt application/CMakeLists.txt cmake/*.cmake 2>/dev/null; then
        local where
        where=$(grep -lE 'C:/(Users|Python)' CMakeLists.txt application/CMakeLists.txt cmake/*.cmake 2>/dev/null || true)
        warn "以下文件含 Windows 硬编码路径（建议改用 find_package / 环境变量）:"
        echo "        $where"
        bad=1
    fi

    # ---------- 3.5 build/ 里的跨平台残留 ----------
    # build/ 目录**与平台强绑定**：CMakeCache、_deps 下的 OpenSSL/SLikeNet
    # 都是按当时的编译器与 ABI 生成的，**绝不可能跨平台复用**。
    #
    # ⚠️ 只判 CMakeCache 里有没有 `C:/Users` 是不够的（实测踩过）：
    #    从 Windows 带过来的 build/_deps/openssl-build/ 里躺着
    #    `libssl.lib` / `libcrypto.lib` / `openssl.exe` / `app.pdb` / Windows 版
    #    `makefile`，而 Linux 侧判据找的是 `libssl.a` -> 判为「无缓存」-> 重新构建，
    #    却又在同一个**已有 Windows 产物**的目录里跑 perl Configure -> **卡死**。
    #    表现为停在 `Using os-specific seed configuration` 之后。
    #
    # 因此：只要 build/ 里出现 Windows 产物（或 Windows 路径），就整体清掉。
    local win_artifact=""
    if [[ -f build/CMakeCache.txt ]] && grep -qiE 'C:/Users|AppData' build/CMakeCache.txt; then
        win_artifact="CMakeCache 含 Windows 路径"
    elif [[ -f build/_deps/openssl-build/libssl.lib ]] \
      || [[ -f build/_deps/openssl-build/libcrypto.lib ]] \
      || [[ -f build/_deps/openssl/bin/openssl.exe ]] \
      || [[ -n "$(find build -maxdepth 3 -name '*.pdb' -print -quit 2>/dev/null)" ]]; then
        win_artifact="build/ 里有 Windows 构建产物"
    fi

    if [[ -n "$win_artifact" ]]; then
        warn "$win_artifact，正在清除 build/ ..."
        echo "        （build/ 与平台强绑定，跨平台切换必须重建；首次会重编 OpenSSL，1~5 分钟）"
        rm -rf build
        fixed=1
    fi

    # ---------- 3.6 LP64 重载塌缩修复（幂等）----------
    # ⚠️ 路径必须是子目录里的真身 application/Python/engine_wrapper.h，
    #    **不能**用根目录的转发 shim（application/engine_wrapper.h）：
    #    shim 里只有两行 #pragma once + #include，下面两个 grep 永远匹配不到，
    #    脚本会静默走到 else 分支打印「已符合 LP64 OK」，本节护栏等于失效。
    if [[ -f application/Python/engine_wrapper.h ]]; then
        if grep -q 'convertToPythonObject(int64_t value)' application/Python/engine_wrapper.h \
        && grep -q 'convertToPythonObject(long value)' application/Python/engine_wrapper.h; then
            log "    修复 engine_wrapper.h 的 LP64 整型重载塌缩 ..."
            cp -f application/Python/engine_wrapper.h application/Python/engine_wrapper.h.bak_lp64fix
            if python3 - <<'PYEOF'
import io, re, sys
p = "application/Python/engine_wrapper.h"
src = open(p, encoding="utf-8", errors="surrogateescape").read()
repl = '''    // ===== 整型转换：不要为 long / uint64_t / int64_t 写三个重载 =====
    // LP64 上 long 与 int64_t 是同一类型，会构成重复声明。
    PyObject* convertToPythonObject(int value) {
        return PyLong_FromLong(value);
    }

    PyObject* convertToPythonObject(unsigned int value) {
        return PyLong_FromUnsignedLong(value);
    }

    template<typename T>
    typename std::enable_if<
        std::is_same<T, long long>::value ||
        std::is_same<T, unsigned long long>::value ||
        std::is_same<T, long>::value ||
        std::is_same<T, unsigned long>::value,
        PyObject*>::type
    convertToPythonObject(T value) {
        return PyLong_FromLongLong((long long)value);
    }

'''
pat_all = re.compile(
    r"[ \t]*PyObject\*\s*convertToPythonObject\(int value\)\s*\{[^{}]*\}"
    r"\s*[ \t]*PyObject\*\s*convertToPythonObject\(long value\)\s*\{[^{}]*\}"
    r"\s*[ \t]*PyObject\*\s*convertToPythonObject\(uint64_t value\)\s*\{[^{}]*\}"
    r"\s*[ \t]*PyObject\*\s*convertToPythonObject\(int64_t value\)\s*\{[^{}]*\}"
    r"\s*(?=[ \t]*PyObject\*\s*convertToPythonObject\(double)", re.S)
new, n = pat_all.subn(repl, src)
if n == 0:
    print("already-fixed")
    sys.exit(0)
if n != 1:
    sys.stderr.write("expected exactly 1 substitution, got %d\n" % n)
    sys.exit(1)
new = new.replace("\nPyObject* convertToPythonObject(double value)",
                  "\n    PyObject* convertToPythonObject(double value)")
open(p, "w", encoding="utf-8", errors="surrogateescape", newline="").write(new)
print("substituted %d" % n)
PYEOF
            then
                if grep -q 'convertToPythonObject(int64_t value)' application/Python/engine_wrapper.h; then
                    warn "    替换后仍残留 int64_t 重载，回滚"
                    cp -f application/Python/engine_wrapper.h.bak_lp64fix application/Python/engine_wrapper.h
                    bad=1
                else
                    rm -f application/Python/engine_wrapper.h.bak_lp64fix
                    ok "    已修复"
                    fixed=1
                fi
            else
                warn "    自动替换失败，跳过"
                [[ -f application/Python/engine_wrapper.h.bak_lp64fix ]] && \
                    cp -f application/Python/engine_wrapper.h.bak_lp64fix application/Python/engine_wrapper.h
                rm -f application/Python/engine_wrapper.h.bak_lp64fix
                bad=1
            fi
        else
            ok "    engine_wrapper.h 整型重载已符合 LP64 OK"
        fi
    fi

    # ---------- 3.7 其它 Windows-only API 快速扫描（只警告）----------
    local suspicious
    suspicious=$(grep -rnE \
        'CreateFileW|CreateFileA|RegOpenKey|GetTickCount64|Sleep\(|InitializeCriticalSection' \
        application/ 2>/dev/null | grep -v '//' | head -5 || true)
    if [[ -n "$suspicious" ]]; then
        warn "发现其他 Windows-only API 调用（未自动修改，需要时人工处理）:"
        echo "$suspicious" | sed 's/^/        /'
    fi

    # ---------- 汇总 ----------
    # ⚠️ 本脚本对**源码**只做两件事：
    #    1) 3.6 engine_wrapper.h 的 LP64 重载修复 —— 不改就编不过，且带备份/回滚（保留自动改）
    #    2) 3.5 清理 build/ —— 那不是源码，是平台绑定的产物
    #    其余全部是「只扫描报告」：大小写、windows.h 守卫、__int64、Windows API 等，
    #    发现问题只打印位置和建议，**绝不自动改写源码**（本工程无版本控制，改动不可回退）。
    if [[ $bad -ne 0 ]]; then
        warn "跨平台检查发现问题（见上）。若为源码问题，请按提示手工修复后重跑。"
    elif [[ $fixed -ne 0 ]]; then
        ok "检查通过（已清理 build/ 或修复 LP64 重载）"
    else
        ok "跨平台检查全部通过，无需修改"
    fi
}

clean_build() {
    log "清除 build/ ..."
    rm -rf build
}

# ---------- 并行度 / ccache ----------
compute_jobs() {
    if [[ -n "$JOBS_OVERRIDE" ]]; then
        echo "$JOBS_OVERRIDE"; return
    fi
    if [[ -n "${VECTOR_JOBS:-}" ]]; then
        echo "$VECTOR_JOBS"; return
    fi
    local mem_kb ncpu mem_jobs
    ncpu="$(nproc 2>/dev/null || echo 2)"
    mem_kb=$(awk '/MemAvailable/ {print $2; exit}' /proc/meminfo 2>/dev/null || echo 2048000)
    mem_jobs=$(( mem_kb / 1536000 ))
    [[ $mem_jobs -lt 1 ]] && mem_jobs=1
    [[ $mem_jobs -gt $ncpu ]] && mem_jobs=$ncpu
    echo "$mem_jobs"
}

# ccache 通过 CMake 官方变量注入。
# ⚠️ 不要用 `export CC="ccache clang"`：CMake 的 Unix Makefiles / Ninja 生成器
#    不会把一个含空格的可执行文件串拆成「启动器 + 编译器」，会直接报
#    "CMAKE_C_COMPILER: ccache clang is not a full path to an existing compiler tool"。
#    正确做法是 CMAKE_<LANG>_COMPILER_LAUNCHER（CMake >= 3.4）。
CMAKE_CCACHE_ARGS=()
setup_ccache() {
    if [[ "${VECTOR_CCACHE:-0}" == "1" ]]; then
        if command -v ccache >/dev/null 2>&1; then
            CMAKE_CCACHE_ARGS=(
                -DCMAKE_C_COMPILER_LAUNCHER=ccache
                -DCMAKE_CXX_COMPILER_LAUNCHER=ccache
            )
            log "已启用 ccache（CMAKE_*_COMPILER_LAUNCHER）"
        else
            warn "VECTOR_CCACHE=1 但未找到 ccache（sudo apt install ccache）"
        fi
    fi
}

# ---------- 构建 ----------
do_build() {
    check_toolchain

    if ! python3 -c "import sysconfig,os,sys; sys.exit(0 if os.path.exists(os.path.join(sysconfig.get_paths()['include'],'Python.h')) else 1)" 2>/dev/null; then
        err "找不到 Python.h"
        echo "    Ubuntu: sudo apt install python3-dev"
        exit 1
    fi

    local jobs; jobs="$(compute_jobs)"
    log "CMake 配置（Ninja / Release）..."

    # ⚠️ set +e 必须覆盖**配置阶段**：脚本是 set -euo pipefail，
    #    而 OpenSSL 的首次源码构建就发生在 cmake configure 里（1~5 分钟）。
    #    若配置失败，默认的 set -e 会立刻退出，用户看不到后面那段
    #    「错误摘要 + 提示 ./build-linux.sh errors」的有用信息。
    set +e
    # ${arr[@]+"${arr[@]}"} 是空数组在 set -u 下的安全展开（bash < 4.4 会报 unbound）
    cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
        ${CMAKE_CCACHE_ARGS[@]+"${CMAKE_CCACHE_ARGS[@]}"} 2>&1 \
        | tee build/build.log
    local cfg_rc="${PIPESTATUS[0]}"
    set -e
    if [[ $cfg_rc -ne 0 ]]; then
        err "CMake 配置失败，完整日志: build/build.log"
        echo ""
        echo "${C_RED}===== 错误摘要（已过滤警告）=====${C_RST}"
        grep -nE 'CMake Error|error:|FAILED:' build/build.log | head -40 || true
        return $cfg_rc
    fi

    log "构建中（-j$jobs，内存感知）..."
    local t0; t0="$(date +%s)"

    # ⚠️ Ninja 只在**完成一个编译单元**时打一行 `[N/M]`；单个巨大的 TU
    #    （SLikeNet / libdatachannel / zlib）在 WSL /mnt/* 上可能耗时数十秒，
    #    期间界面全静。加一个「每 30 秒报一次进度」的心跳兜底，
    #    让人能区分「在编译」与「卡死」。
    #
    # ⚠️ 心跳必须自成**进程组**才能整组清除：它内部会阻塞在 `sleep 30`，
    #    只 kill 父 shell 会留下孤儿 sleep 进程（cmake/_heartbeat.sh 里
    #    实测踩过同样的问题）。`set -m` 让后台作业独立成组。
    local hb_pid=""
    set -m 2>/dev/null || true
    (
        n=0
        while :; do
            sleep 30 2>/dev/null || break
            n=$((n + 30))
            printf '    [心跳] 编译仍在进行中...（已 %s 秒）\n' "$n" >&2
        done
    ) &
    hb_pid=$!
    set +m 2>/dev/null || true

    cleanup_hb() {
        [[ -n "$hb_pid" ]] || return 0
        kill -TERM -- "-$hb_pid" 2>/dev/null || kill -TERM "$hb_pid" 2>/dev/null
        kill -KILL -- "-$hb_pid" 2>/dev/null || kill -KILL "$hb_pid" 2>/dev/null
        wait "$hb_pid" 2>/dev/null || true
    }
    trap cleanup_hb EXIT

    set +e
    if [[ "${VECTOR_QUIET:-0}" == "1" ]]; then
        cmake --build build -j"$jobs" 2>&1 \
            | grep -E '^\[|error:|FAILED:' \
            | tee build/build.log
        rc="${PIPESTATUS[0]}"
    else
        cmake --build build -j"$jobs" 2>&1 | tee build/build.log
        rc="${PIPESTATUS[0]}"
    fi
    set -e

    cleanup_hb
    trap - EXIT
    hb_pid=""

    local t1; t1="$(date +%s)"
    if [[ $rc -ne 0 ]]; then
        err "构建失败（用时 $((t1-t0))s），完整日志: build/build.log"
        echo ""
        echo "${C_RED}===== 错误摘要（已过滤警告）=====${C_RST}"
        grep -nE 'error:|FAILED:' build/build.log | head -40 || true
        echo ""
        echo "${C_DIM}提示：./build-linux.sh errors 可只看 error 行${C_RST}"
        return $rc
    fi
    ok "构建成功（用时 $((t1-t0))s）"
}

verify() {
    local bin="build/application/Program"
    if [[ -x "$bin" ]]; then
        echo ""
        echo "============================================================"
        ok "构建成功"
        echo "============================================================"
        ls -lh "$bin"
        file "$bin" 2>/dev/null || true
    else
        err "没找到可执行文件 $bin"
        exit 1
    fi
}

# 运行前自检：嵌入式 CPython 找不到 stdlib 会直接起不来
check_python_runtime() {
    log "Python 运行时自检..."

    local pyver py_prefix enc
    pyver="$(python3 -c 'import sys;print("%d.%d"%sys.version_info[:2])' 2>/dev/null || true)"
    py_prefix="$(python3 -c 'import sys;print(sys.prefix)' 2>/dev/null || true)"
    if [[ -z "$pyver" || -z "$py_prefix" ]]; then
        err "无法执行 python3，请先 sudo apt install python3"
        return 1
    fi

    enc="$py_prefix/lib/python$pyver/encodings"
    if [[ -d "$enc" ]]; then
        ok "    stdlib: $py_prefix/lib/python$pyver （encodings 存在）"
    else
        # Ubuntu 上常见位置（venv 或系统）
        if [[ -d "/usr/lib/python$pyver/encodings" ]]; then
            ok "    stdlib: /usr/lib/python$pyver （encodings 存在）"
            enc="/usr/lib/python$pyver/encodings"
        else
            err "    找不到 $enc 也找不到 /usr/lib/python$pyver/encodings"
            echo "        请执行: sudo apt install python3"
            return 1
        fi
    fi

    if [[ -n "${PYTHONHOME:-}" ]]; then
        if [[ ! -d "$PYTHONHOME/lib/python$pyver/encodings" ]]; then
            warn "    \$PYTHONHOME=$PYTHONHOME 下没有 stdlib，请 unset PYTHONHOME 后再运行"
        fi
    fi

    local bin="build/application/Program"
    if [[ -f "$bin" ]] && command -v readelf >/dev/null 2>&1; then
        local missing=""
        while read -r lib; do
            [[ -z "$lib" ]] && continue
            case "$lib" in
                libpython3*) ;;
                *) continue ;;
            esac
            if ! { [[ -e "$py_prefix/lib/$lib" ]] || \
                   [[ -e "/usr/lib/x86_64-linux-gnu/$lib" ]] || \
                   ldconfig -p 2>/dev/null | grep -q "$lib"; }; then
                missing="$missing $lib"
            fi
        done < <(readelf -d "$bin" 2>/dev/null | sed -n 's/.*(NEEDED).*\[\(.*\)\].*/\1/p')

        if [[ -n "$missing" ]]; then
            warn "    Program 依赖的库未在默认路径找到:$missing"
            echo "        尝试: export LD_LIBRARY_PATH=\"$py_prefix/lib:\$LD_LIBRARY_PATH\""
        else
            ok "    libpython 动态依赖可解析"
        fi
    fi

    if [[ -f "$bin" ]]; then
        local magic
        magic="$(head -c 2 "$bin" 2>/dev/null | od -An -tx1 | tr -d ' \n')"
        if [[ "$magic" == "4d5a" ]]; then
            err "    $bin 是 Windows PE（MZ），不能在 Linux 运行"
            echo "        请删掉它重新编译，不要从 Windows 部署包拷贝。"
            return 1
        elif [[ "$magic" != "7f45" ]]; then
            warn "    $bin 魔数异常 ($magic)，预期 7f45(ELF)"
        fi
    fi

    ok "    Python 运行时自检通过"
}

run_program() {
    local bin="build/application/Program"

    # ⚠️ 自检必须在**激活 venv 之前**跑。check_python_runtime 用 python3 自省
    #    sys.prefix 去找 stdlib；一旦 venv 已激活，python3 指向 venv，
    #    sys.prefix 变成 venv 目录，会得出「找不到 encodings」的错误结论。
    check_python_runtime || { err "运行时自检未通过，已中止"; exit 1; }

    # 自检通过后再激活 venv（供启动器的 requests / pycryptodome 用）
    if [[ -f "$VENV_DIR/bin/activate" && -z "${VIRTUAL_ENV:-}" ]]; then
        # shellcheck disable=SC1091
        source "$VENV_DIR/bin/activate"
    fi
    log "启动 $bin ..."
    exec "$bin" "$@"
}

show_errors_only() {
    if [[ ! -f build/build.log ]]; then
        warn "没有 build/build.log，先跑一次构建"
        return 1
    fi
    log "最近一次构建的 error / FAILED 行："
    grep -nE 'error:|FAILED:' build/build.log | head -60 || ok "没有任何 error 🎉"
}

# ---------- 主命令分发 ----------
setup_ccache

case "$CMD" in
    deps)
        install_deps
        ;;
    fix)
        apply_fixes
        ;;
    errors)
        show_errors_only
        ;;
    clean)
        clean_build
        apply_fixes
        do_build
        verify
        ;;
    run)
        apply_fixes
        do_build
        verify
        run_program "${@:2}"
        ;;
    build|"")
        apply_fixes
        do_build
        verify
        ;;
    *)
        echo "用法: $0 [-jN] [build|clean|fix|deps|errors|run]"
        echo "  build   默认：自动修复 + 配置 + 构建"
        echo "  clean   清掉 build/ 后重建"
        echo "  fix     只跑跨平台自动修复 + 检查"
        echo "  deps    用 apt 安装系统依赖并准备 Python venv"
        echo "  errors  只显示最近一次构建的错误行"
        echo "  run     构建完成后运行"
        echo ""
        echo "环境变量:"
        echo "  VECTOR_JOBS=4       并行度（默认按内存自动）"
        echo "  VECTOR_CCACHE=1     启用 ccache"
        echo "  VECTOR_QUIET=1      只显示 error，隐藏警告"
        echo "  VECTOR_SKIP_PYDEPS=1  跳过 requests/pycryptodome 安装（网络受限）"
        echo "  CC / CXX            指定编译器"
        exit 1
        ;;
esac