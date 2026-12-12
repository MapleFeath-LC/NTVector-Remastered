#!/data/data/com.termux/files/usr/bin/bash
# ============================================================
# build-termux.sh —— 在 Android Termux 里一键配置并编译 Vector
#
# 用法:
#   chmod +x build-termux.sh
#   ./build-termux.sh              # 自动修复 + 配置 + 构建（默认）
#   ./build-termux.sh deps         # 只安装 Termux 依赖包
#   ./build-termux.sh fix          # 只跑跨平台自动修复 + 检查
#   ./build-termux.sh clean        # 清掉 build/ 后重建
#   ./build-termux.sh errors       # 只重跑构建并打印 error 行（过滤警告）
#   ./build-termux.sh run          # 构建完顺便跑起来（含 Python 运行时自检）
#   ./build-termux.sh -j4 build    # 手动指定并行度
#
# 环境变量:
#   VECTOR_JOBS   并行度（默认按内存自动计算）
#   VECTOR_CCACHE 1=启用 ccache（需先 pkg install ccache）
#   VECTOR_QUIET  1=隐藏编译警告（只显示 error）
#   VECTOR_PIP_TIMEOUT pip 单次网络请求超时秒数（默认 30）
#
# 前置条件:
#   - 工程必须放在 $HOME 下（如 ~/Vector）。
#     /sdcard、/storage 是 Android FUSE 文件系统，不支持符号链接，
#     OpenSSL 的构建过程会直接失败。脚本会提前拦住这种情况。
#   - 路径不能含空格（OpenSSL 的 perl Configure 不转义）。
# ============================================================
set -euo pipefail

# ---------- 颜色（必须在 CRLF 自愈之前定义：自愈路径会用到它们，
#                而 set -u 下引用未定义变量会直接退出）----------
if [[ -t 1 ]]; then
    C_RED=$'\033[31m'; C_GRN=$'\033[32m'; C_YEL=$'\033[33m'
    C_CYN=$'\033[36m'; C_DIM=$'\033[2m';  C_RST=$'\033[0m'
else
    C_RED=""; C_GRN=""; C_YEL=""; C_CYN=""; C_DIM=""; C_RST=""
fi

# ---------- 0. CRLF 自愈 ----------
# 若脚本从 Windows 侧（如通过 git、共享盘、/mnt/* 挂载）拷到 Linux/Android，
# 行尾可能变成 CRLF，此时 shebang 会解析成 `bash\r` 并报
#   /usr/bin/env: 'bash\r': No such file or directory
# 与其让人手工 sed，不如在**任何逻辑之前**自检并原地转换后重新执行。
#
# ⚠️ 不能用 `grep -q $'\r'` 检测：MSYS/Cygwin 的 grep 跑文本模式会自动吞掉 \r，
#    恒为「没找到」。用 bash 内置的 [[ == *$'\r'* ]] 最可靠（不依赖任何外部命令）。
_self="${BASH_SOURCE[0]}"
_has_cr=0
if [[ -r "$_self" ]]; then
    _head=$(head -c 4096 -- "$_self" 2>/dev/null || true)
    if [[ "$_head" == *$'\r'* ]]; then _has_cr=1; fi
    unset _head
fi
if [[ $_has_cr -eq 1 ]]; then
    if command -v tr >/dev/null 2>&1; then
        printf '%s[*]%s 检测到 CRLF 行尾，正在转换为 LF 并重新执行...\n' "$C_CYN" "$C_RST"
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

log()  { printf '%s[*]%s %s\n' "$C_CYN" "$C_RST" "$*"; }
ok()   { printf '%s[✓]%s %s\n' "$C_GRN" "$C_RST" "$*"; }
warn() { printf '%s[!]%s %s\n' "$C_YEL" "$C_RST" "$*"; }
err()  { printf '%s[✗]%s %s\n' "$C_RED" "$C_RST" "$*" >&2; }

PROJECT_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$PROJECT_ROOT"

# ---------- 解析 -j 参数 ----------
JOBS_OVERRIDE=""
if [[ "${1:-}" == -j* ]]; then
    JOBS_OVERRIDE="${1#-j}"
    [[ -z "$JOBS_OVERRIDE" && -n "${2:-}" ]] && { JOBS_OVERRIDE="$2"; shift; }
    shift
fi

# ---------- 1. 路径检查 ----------
if [[ "$PROJECT_ROOT" == /storage/* || "$PROJECT_ROOT" == /sdcard/* ]]; then
    err "工程位于外置存储: $PROJECT_ROOT"
    echo "    Android FUSE 不支持符号链接，OpenSSL 无法构建。"
    echo "    请先搬到内部存储再重试："
    echo "      cp -r \"$PROJECT_ROOT\" ~/Vector && cd ~/Vector && ./build-termux.sh"
    exit 1
fi

# 路径含空格会让 OpenSSL 的 perl Configure 与部分第三方脚本失败，
# 且报错点远离真正原因，这里提前拦下。
case "$PROJECT_ROOT" in
    *[[:space:]]*)
        err "工程路径含空格，OpenSSL 构建会失败: $PROJECT_ROOT"
        echo "    请移到不含空格的路径（如 ~/Vector）后重试。"
        exit 1
        ;;
esac

# ---------- 1b. Termux 环境自检 ----------
if [[ -n "${TERMUX_VERSION:-}" || -d /data/data/com.termux ]]; then
    if [[ -z "${PREFIX:-}" ]]; then
        err "检测到 Termux 但 \$PREFIX 为空，环境异常（试试重开终端）"
        exit 1
    fi
    if [[ "$PROJECT_ROOT" != "$HOME"/* ]]; then
        warn "工程不在 \$HOME 下（$PROJECT_ROOT），Android 上可能有权限/符号链接问题"
        echo "    建议：cp -r \"$PROJECT_ROOT\" ~/Vector && cd ~/Vector && ./build-termux.sh"
    fi
    log "Termux 环境: PREFIX=$PREFIX"
fi

log "工程根目录: $PROJECT_ROOT"

CMD="${1:-build}"

# ---------- 2. 安装依赖 ----------
install_deps() {
    log "安装 Termux 依赖包..."
    pkg update -y
    # 构建期：
    #   python-dev 提供 Python.h（部分镜像需显式装；重复安装幂等）
    #   openssl-dev 供 find_package(OpenSSL) 命中（根 CMakeLists 里 OpenSSL 早于 SLikeNet）
    #   libffi / libsodium 供启动器侧 requests / pycryptodome 用（非构建必需，但一次装齐省事）
    # 说明：zlib 用工程内 vendored 版本（add_subdirectory），不需要 pkg zlib；
    #      Threads 由 Bionic 直接提供（pthread 已并入 libc）。
    pkg install -y clang cmake ninja perl make git wget file pkg-config \
                   openssl openssl-dev python python-dev \
                   libffi libsodium
    ok "依赖安装完成"

    log "安装 Python 侧依赖（启动器用）..."
    # 启动器需要 requests + pycryptodome；装在 Termux 的 user site 里
    #
    # ⚠️ 三处刻意的写法，都有前车之鉴（见 build-linux.sh 同段注释）：
    #   1) **绝不 `pip install --upgrade pip`**：pip 升级要先卸载正在运行的自己，
    #      在网络文件系统（WSL /mnt/*、部分 Android 挂载）上 rename/unlink 会无限阻塞，
    #      表现为卡在 `Found existing installation: pip <ver>`。这不是慢，是死锁。
    #   2) **不把输出重定向到 /dev/null**：联网安装静默数十秒，用户无法区分
    #      「在下东西」和「卡死」。
    #   3) 给 --timeout / --retries，失败只警告，绝不中断构建（编译不需要这些包）。
    if command -v pip >/dev/null 2>&1; then
        pip install --timeout "${VECTOR_PIP_TIMEOUT:-30}" --retries 2 \
            requests pycryptodome || warn "pip 安装失败，启动器将无法登录（不影响编译）"
    else
        warn "没找到 pip，请执行 pkg install python-pip"
    fi
    ok "Python 侧依赖处理完成"
}

# 构建前确认关键工具齐备，避免 CMake 跑到一半才炸
check_toolchain() {
    local missing=() t
    for t in clang cmake ninja perl make; do
        command -v "$t" >/dev/null 2>&1 || missing+=("$t")
    done
    if [[ ${#missing[@]} -gt 0 ]]; then
        err "缺少构建工具: ${missing[*]}"
        echo "    请先执行: $0 deps"
        exit 1
    fi

    # Python.h 必须有，否则 find_package(Python3 Development) 落空，
    # CMake 会走 fallback 分支并最终在链接期报一堆 undefined reference
    if ! command -v python3 >/dev/null 2>&1; then
        err "缺少 python3，请执行: $0 deps"
        exit 1
    fi
    local pyinc
    pyinc="$(python3 -c 'import sysconfig;print(sysconfig.get_paths()["include"])' 2>/dev/null || true)"
    if [[ -z "$pyinc" || ! -f "$pyinc/Python.h" ]]; then
        err "找不到 Python.h（python3-config 给出: ${pyinc:-<空>}）"
        echo "    请执行: pkg install python-dev"
        exit 1
    fi

    # OpenSSL 开发头：find_package(OpenSSL) 靠它命中
    if [[ ! -f "${PREFIX:-/usr}/include/openssl/ssl.h" ]]; then
        err "找不到 openssl/ssl.h，请执行: pkg install openssl-dev"
        exit 1
    fi
}

# ============================================================
# 3. 跨平台自动修复
#    所有修复都必须是**幂等**的：重复运行不产生副作用。
# ============================================================
apply_fixes() {
    log "跨平台自动修复..."
    local fixed=0 bad=0

    # ---------- 3.1 include 大小写（Android 文件系统大小写敏感）----------
    # 磁盘上 SLikeNet 的头文件目录名是**全小写** Source/include/slikenet。
    # 因此所有引用都必须写成小写 slikenet/。
    # ⚠️ 方向不能反：把 slikenet/ 改成 SLikeNet/ 会直接制造 file not found。
    local slike_dir="application/include/SLikeNet-master"
    if [[ -d "$slike_dir" ]]; then
        # 3.1a 目录名本身必须是小写
        if [[ ! -d "$slike_dir/Source/include/slikenet" ]]; then
            warn "    找不到目录 $slike_dir/Source/include/slikenet（大小写敏感平台上必须有）"
            bad=1
        fi

        # 3.1b/3.1c SLikeNet 大小写检查（只扫描，不改写）
        # ⚠️ 历史实现用 `sed -i 's|SLikeNet/|slikenet/|g'` 就地改第三方与自有源码。
        #    虽然幂等（改完就再也匹配不到），但本工程**没有版本控制**，任何自动
        #    改写都不可回退，也让人分不清「源码本来是对的」还是「被脚本抹过的」。
        #    大小写是代码缺陷，由人显式修一次即可永久正确。
        # ⚠️ 源码已迁入子目录（Core/ Crypto/ Network/ Packets/ Python/ ...），
        #    原来不递归的 `application/*.cpp application/*.h` 会**静默扫不到任何东西**。
        #    改成递归 grep，并用 --exclude-dir=include 避开第三方目录里的同名串。
        if grep -rq 'SLikeNet/' "$slike_dir/Source" 2>/dev/null \
           || grep -rq --include='*.cpp' --include='*.h' --include='*.c' --exclude-dir=include \
                     'SLikeNet/' application/ 2>/dev/null; then
            warn "    发现 SLikeNet/ 大小写错误（大小写敏感平台上会 file not found）："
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

    # 3.1d CMake 里的 include 路径也不能写大写
    if grep -q 'Source/include/SLikeNet' application/CMakeLists.txt 2>/dev/null; then
        warn "    application/CMakeLists.txt 引用 Source/include/SLikeNet（大写），"
        warn "    磁盘实际是 Source/include/slikenet -> 会在配置/编译期 file not found"
        bad=1
    fi

    # 3.1e 必须删掉 `Source/include/slikenet` 这一条 -I（危险项，不是大小写问题）
    # 该目录含 assert.h / string.h / time.h 三个与 C 标准库同名的头。
    # 一旦进入搜索路径：
    #   slikenet/assert.h:16 的 `#include <assert.h>` 解析回它自己
    #     -> "#include nested depth 200 exceeds maximum"
    #   string.h 被劫持 -> <cstring> 不再提供 memcmp -> guiddef.h: 'memcmp' not declared
    # 两者同一个根因。<slikenet/X.h> 由 Source/include 满足，裸 <X.h> 由 Source/ 下
    # 154 个转发头满足，删掉这条不会缺任何头。
    if [[ -f application/CMakeLists.txt ]]; then
        if grep -qE '^[[:space:]]*\$\{CMAKE_CURRENT_SOURCE_DIR\}/include/SLikeNet-master/Source/include/slikenet[[:space:]]*$' \
             application/CMakeLists.txt; then
            warn "    application/CMakeLists.txt 含危险包含路径 Source/include/slikenet："
            grep -nE '^[[:space:]]*\$\{CMAKE_CURRENT_SOURCE_DIR\}/include/SLikeNet-master/Source/include/slikenet[[:space:]]*$' \
                application/CMakeLists.txt | sed 's/^/        /'
            echo "        必须删除该行：它会让 <assert.h> 自包含成环"
            echo "        （slikenet/assert.h 的 #include <assert.h> 解析回自身，嵌套深度 200），"
            echo "        并使 <string.h> 被劫持导致 'memcmp' not declared。"
            echo "        （本脚本不会自动改写源码 —— 工程无版本控制，改动不可回退）"
            bad=1
        else
            ok "    Source/include/slikenet 未出现在包含路径中 OK"
        fi
    fi

    # ---------- 3.2 THREAD_PRIORITY_* 检查（只检查，不改源码）----------
    # THREAD_PRIORITY_* 是 Windows SDK 常量，非 Windows 上未定义。
    # 源码里这些调用**必须**在 #ifdef _WIN32 内（源文件已如此处理）。
    #
    # ⚠️ 早期版本这里用 sed 把标识符就地替换成 0，属于**破坏性**做法：
    #    它会连注释一起改写、把源码改得与 Windows 版本不一致，
    #    而且改完不可回退（本仓库无 VCS）。现改为只扫描报告。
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
  || { warn "    以下 THREAD_PRIORITY_* 不在 #ifdef _WIN32 内，Termux 会编译失败："; \
       echo "$tp_bad" | sed 's/^/        /'; bad=1; }

    # ---------- 3.3 顶层 windows.h 必须有条件守卫（只扫描，不改写）----------
    # 应用代码里若直接 #include <windows.h> 会在 Linux/Android 报 file not found。
    #
    # ⚠️ 历史实现是**破坏性且非幂等**的：它用
    #        grep -qE '^#include <windows\.h>' "$f"   # 不判守卫深度
    #    命中后 awk 插一层 `#ifdef _WIN32 ... #endif`。但只要该 include 本来
    #    就已经在守卫内（grep 照样命中），每跑一次脚本就会**再多包一层**，
    #    跑第 N 次就嵌套 N 层。本工程**没有版本控制**，源码被逐步污染后不可回退。
    #
    # 正确判据是「该 include 是否位于 _WIN32 守卫的**深度 0**」——
    # 用 Python 做守卫深度跟踪（与 build-linux.sh 的 3.2 完全同一套逻辑），
    # 只报告不修改：凡是暴露在守卫外的 windows.h 都打印位置，由人显式修一次。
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
  || { warn "    以下 windows.h 不在 #ifdef _WIN32 内，Linux/Android 会报 file not found："; \
       echo "$winh_bad" | sed 's/^/        /'; \
       echo "        修复: 用 #ifdef _WIN32 / #endif 包住该 include"; \
       echo "        （本脚本不会自动改写源码 —— 工程无版本控制，改动不可回退）"; \
       bad=1; }

    # ---------- 3.3b __int64 / unsigned __int64 兼容（Linux/Android 上均未定义）----------
    # `__int64` 是 MSVC 关键字，Clang/GCC 在 Windows 目标下认它，在 Linux/Android 下**不认**
    # （Android 用 bionic + Clang，与 Linux 同样是 LP64，行为一致）。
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
  || { warn "    以下文件用了 __int64 但拿不到兼容定义（Android 会编译失败）："; \
       echo "$i64_bad" | sed 's/^/        /'; bad=1; }

    # ---------- 3.3c 类内「成员名 == 类型名」导致的 Clang/GCC 硬错误 ----------
    # ⚠️ 与 build-linux.sh 的 3.3c 完全同源：Clang 18+（NDK 27 / Termux）与 GCC 13+
    #    都会把类作用域内的「名字含义改变」判为 **error**，最典型写法：
    #        enum InputMode { ... };
    #        struct P { InputMode InputMode = UNDEFINED; };
    #    ⇒ Windows(MSVC) 编得过、Android 编不过。预检出来，别等整轮编译白跑。
    #    修法：成员名改小驼峰（inputMode），线格式与协议类型名都不受影响。
    #
    #    ⚠️ 两条**必须排除**的近似写法（不触发该诊断，报了就是误报）：
    #      · `std::mutex mutex;`      —— 类型带 `::` 限定，未使用外层裸名
    #      · `struct ucred ucred;`    —— 罗列式说明符走 tag 查找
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
) && ok "    类内成员名 / 类型名无重名（changes meaning 不会触发）" \
  || { warn "    以下位置「成员名与类型名同名」，Clang/GCC 会报 error 导致构建失败："; \
       echo "$cm_bad" | sed 's/^/        /'; \
       echo "        修法：把成员名改成小驼峰（如 InputMode -> inputMode），"; \
       echo "        并同步改所有使用点（grep -rn '\\.InputMode\\|->InputMode' application/）"; \
       bad=1; }

    # ---------- 3.4 CMake 里 Windows 硬编码路径（只警告不自动改） ----------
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
    # ⚠️ 只判 CMakeCache 里有没有 `C:/Users` 是不够的（Linux 侧实测踩过）：
    #    从 Windows 带过来的 build/_deps/openssl-build/ 里躺着
    #    `libssl.lib` / `libcrypto.lib` / `openssl.exe` / `app.pdb`，
    #    而 Android/Linux 侧判据找的是 `libssl.a` -> 判为「无缓存」-> 重新构建，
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
    # Windows 是 LLP64（long=4B），Android/Linux 是 LP64（long=8B，bionic 里
    # int64_t 就是 long）。于是 `long` / `uint64_t` / `int64_t` 三个「看起来不同」的
    # 重载在 LP64 上会塌缩成重复声明：
    #   error: 'convertToPythonObject(int64_t)' cannot be overloaded
    #          with 'convertToPythonObject(long)'
    # 正确做法不是删掉某一个（那样会改变 64 位语义），而是按「类型同一性」约束，
    # 故这里直接替换成等价且两平台通用的写法。
    #
    # ⚠️ 路径必须是子目录里的真身 application/Python/engine_wrapper.h，
    #    **不能**用根目录的转发 shim（application/engine_wrapper.h）：
    #    shim 里只有两行 #pragma once + #include，下面的 grep 永远匹配不到，
    #    脚本会静默打印「已符合 LP64 OK」，本节护栏等于失效。
    if [[ -f application/Python/engine_wrapper.h ]]; then
        # 仅当仍存在旧式三连重载时才动手 -> 天然幂等
        if grep -q 'convertToPythonObject(int64_t value)' application/Python/engine_wrapper.h \
        && grep -q 'convertToPythonObject(long value)' application/Python/engine_wrapper.h; then
            log "    修复 engine_wrapper.h 的 LP64 整型重载塌缩 ..."
            cp -f application/Python/engine_wrapper.h application/Python/engine_wrapper.h.bak_lp64fix
            if python3 - <<'PYEOF'
import io, re, sys
p = "application/Python/engine_wrapper.h"
src = open(p, encoding="utf-8", errors="surrogateescape").read()
# 匹配从 `convertToPythonObject(long value)` 到 `convertToPythonObject(double` 之前
pat = re.compile(
    r"[ \t]*PyObject\*\s*convertToPythonObject\(long value\)\s*\{.*?\n"
    r"(?=[ \t]*PyObject\*\s*convertToPythonObject\(double)",
    re.S)
repl = '''    // ===== 整型转换：不要为 long / uint64_t / int64_t 写三个重载 =====
    // 这三个「看起来不同」的重载在 LP64 上并不互异，会直接编译失败：
    //   Windows(LLP64): long=4B, int64_t=long long, uint64_t=unsigned long long
    //                   -> 三种类型互异，能编译（所以此 bug 长期只在 Android 上暴露）
    //   Android/Linux(LP64): bionic 的 stdint.h 里
    //       #if __LP64__ : typedef long __int64_t; typedef unsigned long __uint64_t;
    //     => int64_t 就是 long、uint64_t 就是 unsigned long
    //     => `long` 与 `int64_t` 是同一类型，构成重复声明：
    //        error: 'convertToPythonObject(int64_t)' cannot be overloaded
    //               with 'convertToPythonObject(long)'
    // 改为：只保留 int / unsigned int 两个具体重载，其余整型交给一个按
    // **类型同一性**（而非 sizeof）约束的模板。int64_t/uint64_t 在任何 ABI 上
    // 都必然是 long / unsigned long / long long / unsigned long long 之一，
    // 因此该模板必定能接住它们，且只实例化出一版。
    PyObject* convertToPythonObject(int value) {
        return PyLong_FromLong(value);
    }

    // 32 位无符号必须显式给出：否则 uint32_t 在 int / long / double 之间产生
    // 算术提升歧义（这是原有实现就存在的问题，顺带修掉）。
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

# 严格锚定「旧式三联重载」：必须同时出现 int / long / uint64_t / int64_t 四个
# 单参重载，紧随其后是 double。这样对已修复的文件**不可能**再次匹配 -> 幂等。
pat_all = re.compile(
    r"[ \t]*PyObject\*\s*convertToPythonObject\(int value\)\s*\{[^{}]*\}"
    r"\s*[ \t]*PyObject\*\s*convertToPythonObject\(long value\)\s*\{[^{}]*\}"
    r"\s*[ \t]*PyObject\*\s*convertToPythonObject\(uint64_t value\)\s*\{[^{}]*\}"
    r"\s*[ \t]*PyObject\*\s*convertToPythonObject\(int64_t value\)\s*\{[^{}]*\}"
    r"\s*(?=[ \t]*PyObject\*\s*convertToPythonObject\(double)", re.S)
new, n = pat_all.subn(repl, src)
if n == 0:
    # 没有旧式三联块 = 已经是新写法，直接成功退出（幂等路径）
    print("already-fixed")
    sys.exit(0)
if n != 1:
    sys.stderr.write("expected exactly 1 substitution, got %d\n" % n)
    sys.exit(1)
# 还原被正则吃掉的缩进（double 重载的前导空白）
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
                    ok "    已修复（64 位语义不变，LP64/LLP64 均可编译）"
                    fixed=1
                fi
            else
                warn "    自动替换失败，跳过（可手工参照 docs/跨平台构建.md 3.4 第 11 条）"
                [[ -f application/Python/engine_wrapper.h.bak_lp64fix ]] && \
                    cp -f application/Python/engine_wrapper.h.bak_lp64fix application/Python/engine_wrapper.h
                rm -f application/Python/engine_wrapper.h.bak_lp64fix
                bad=1
            fi
        else
            ok "    engine_wrapper.h 整型重载已符合 LP64 OK"
        fi
    fi

    # ---------- 3.7 其它 Windows-only API 快速扫描（只警告） ----------
    # 给后续排查省点事：列出可疑但未自动修复的项
    local suspicious
    suspicious=$(grep -rnE \
        'CreateFileW|CreateFileA|RegOpenKey|GetTickCount64|Sleep\(|InitializeCriticalSection' \
        application/ 2>/dev/null | grep -v '//' | head -5 || true)
    if [[ -n "$suspicious" ]]; then
        warn "发现其他 Windows-only API 调用（未自动修改，需要时人工处理）:"
        echo "$suspicious" | sed 's/^/        /'
    fi

    # ---------- 汇总 ----------
    if [[ $bad -ne 0 ]]; then
        warn "修复检查发现问题（见上），仍继续尝试构建"
    elif [[ $fixed -ne 0 ]]; then
        ok "自动修复完成（源码已改动）"
    else
        ok "修复检查全部通过，无需修改"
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
    mem_jobs=$(( mem_kb / 1536000 ))   # 每并发进程预留 ~1.5GB
    [[ $mem_jobs -lt 1 ]] && mem_jobs=1
    [[ $mem_jobs -gt $ncpu ]] && mem_jobs=$ncpu
    echo "$mem_jobs"
}

setup_ccache() {
    if [[ "${VECTOR_CCACHE:-0}" == "1" ]]; then
        if command -v ccache >/dev/null 2>&1; then
            export CC="ccache ${CC:-clang}"
            export CXX="ccache ${CXX:-clang++}"
            log "已启用 ccache"
        else
            warn "VECTOR_CCACHE=1 但未找到 ccache（pkg install ccache）"
        fi
    fi
}

# ---------- 构建 ----------
do_build() {
    check_toolchain

    # Python.h 缺失时 CMake 会 FATAL_ERROR，这里提前给出可操作提示
    if ! python3 -c "import sysconfig,os,sys; sys.exit(0 if os.path.exists(os.path.join(sysconfig.get_paths()['include'],'Python.h')) else 1)" 2>/dev/null; then
        err "找不到 Python.h（python3 的 include 目录里没有）"
        echo "    Termux: pkg install python python-dev"
        exit 1
    fi

    local jobs; jobs="$(compute_jobs)"
    log "CMake 配置（Ninja / Release）..."
    cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release

    log "构建中（-j$jobs，内存感知）..."
    local t0; t0="$(date +%s)"

    # ⚠️ Ninja 只在**完成一个编译单元**时打一行 `[N/M]`；单个巨大的 TU
    #    （SLikeNet / libdatachannel / zlib）在手机上可能耗时数十秒，
    #    VECTOR_QUIET=1 时更是只剩 error 行。期间界面全静 —— 加一个
    #    「每 30 秒报一次进度」的心跳兜底，让人能区分「在编译」与「卡死」。
    #
    # ⚠️ 心跳必须自成**进程组**才能整组清除：它内部会阻塞在 `sleep 30`，
    #    只 kill 父 shell 会留下孤儿 sleep 进程。`set -m` 让后台作业独立成组。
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

    # 任何退出路径（正常/出错/Ctrl-C）都必须收拾掉心跳
    # ⚠️ 注意 bash 的语义局限：`trap ... INT` 在脚本正阻塞于**外部命令**时不会立刻
    #    生效（bash 等该命令跑完才处理 trap）。这里不构成问题——真实 Ctrl-C 会由
    #    终端把 SIGINT 发给**整个前台进程组**，ninja 自己先退出，控制权回到脚本后
    #    trap 随即执行清理。所以只要保证心跳退出时能被整组 kill 即可。
    # shellcheck disable=SC2317  # 由 trap 调用，静态分析看不到
    _cleanup_hb() {
        [[ -n "$hb_pid" ]] || return 0
        kill -TERM -- "-$hb_pid" 2>/dev/null || kill -TERM "$hb_pid" 2>/dev/null
        kill -KILL -- "-$hb_pid" 2>/dev/null || kill -KILL "$hb_pid" 2>/dev/null
        wait "$hb_pid" 2>/dev/null || true
    }
    trap _cleanup_hb EXIT INT TERM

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

    _cleanup_hb
    trap - EXIT INT TERM
    hb_pid=""

    local t1; t1="$(date +%s)"
    if [[ $rc -ne 0 ]]; then
        err "构建失败（用时 $((t1-t0))s），完整日志: build/build.log"
        echo ""
        echo "${C_RED}===== 错误摘要（已过滤警告）=====${C_RST}"
        grep -nE 'error:|FAILED:' build/build.log | head -40 || true
        echo ""
        echo "${C_DIM}提示：./build-termux.sh errors 可只看 error 行${C_RST}"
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

# 运行前自检：嵌入式 CPython 找不到 stdlib 会直接
#   Fatal Python error: Failed to import encodings module
# 整个进程起不来。这里提前确认「二进制能看到的 stdlib」与「本机真实 stdlib」一致。
check_python_runtime() {
    log "Python 运行时自检..."

    # 1) 系统 Python 的 stdlib 位置（嵌入式解释器默认也会用这个 prefix）
    local pyver py_prefix enc
    pyver="$(python3 -c 'import sys;print("%d.%d"%sys.version_info[:2])' 2>/dev/null || true)"
    py_prefix="$(python3 -c 'import sys;print(sys.prefix)' 2>/dev/null || true)"
    if [[ -z "$pyver" || -z "$py_prefix" ]]; then
        err "无法执行 python3，请先 pkg install python"
        return 1
    fi

    enc="$py_prefix/lib/python$pyver/encodings"
    if [[ -d "$enc" ]]; then
        ok "    stdlib: $py_prefix/lib/python$pyver （encodings 存在）"
    else
        err "    找不到 $enc"
        echo "        嵌入式解释器会报 'No module named encodings' 并直接退出。"
        echo "        请执行: pkg install python"
        return 1
    fi

    # 2) 关键的陷阱：PYTHONHOME / 工作目录不能指向没有 stdlib 的地方。
    #    旧代码在 POSIX 上调用 Py_SetPythonHome(L".")，
    #    使解释器去 <cwd>/lib/pythonX.Y 找 stdlib -> 必然失败。
    if [[ -n "${PYTHONHOME:-}" ]]; then
        if [[ ! -d "$PYTHONHOME/lib/python$pyver/encodings" ]]; then
            warn "    \$PYTHONHOME=$PYTHONHOME 下没有 stdlib，请 unset PYTHONHOME 后再运行"
        fi
    fi

    # 3) 动态依赖：嵌入式 libpython 必须能被 linker 找到。
    #    Termux 的 libpython3.X.so 在 $PREFIX/lib，通常已在默认搜索路径里；
    #    但若 Program 链接的是自编译版本（CMake 里 Python3_LIBRARIES 指向别处），
    #    或者 $PREFIX/lib 不在 LD_LIBRARY_PATH 且 rpath 没写对，会在启动时报
    #    "CANNOT LINK EXECUTABLE ... library libpython3.X.so not found"。
    local bin="build/application/Program"
    if [[ -f "$bin" ]] && command -v readelf >/dev/null 2>&1; then
        local missing=""
        while read -r lib; do
            [[ -z "$lib" ]] && continue
            # 只查 libpython；其余依赖由 linker 自己的缓存处理
            case "$lib" in
                libpython3*) ;;
                *) continue ;;
            esac
            if ! { [[ -e "$py_prefix/lib/$lib" ]] || \
                   [[ -e "/system/lib64/$lib" ]] || \
                   [[ -e "/system/lib/$lib" ]]; }; then
                missing="$missing $lib"
            fi
        done < <(readelf -d "$bin" 2>/dev/null | sed -n 's/.*(NEEDED).*\[\(.*\)\].*/\1/p')

        if [[ -n "$missing" ]]; then
            err "    Program 依赖的库找不到:$missing"
            echo "        尝试: export LD_LIBRARY_PATH=\"$py_prefix/lib:\$LD_LIBRARY_PATH\""
            return 1
        fi
        ok "    libpython 动态依赖可解析"
    fi

    # 4) Program 必须是 ELF；从 Windows 部署包误拷过来的 PE 会 Exec format error
    if [[ -f "$bin" ]]; then
        local magic
        magic="$(head -c 2 "$bin" 2>/dev/null | od -An -tx1 | tr -d ' \n')"
        if [[ "$magic" == "4d5a" ]]; then
            err "    $bin 是 Windows PE（MZ），不能在 Termux 运行"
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
    check_python_runtime || { err "运行时自检未通过，已中止"; exit 1; }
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
        echo "  deps    只安装 Termux 依赖包"
        echo "  errors  只显示最近一次构建的错误行"
        echo "  run     构建完成后运行"
        echo ""
        echo "环境变量:"
        echo "  VECTOR_JOBS=4    并行度（默认按内存自动）"
        echo "  VECTOR_CCACHE=1  启用 ccache"
        echo "  VECTOR_QUIET=1   只显示 error，隐藏警告"
        exit 1
        ;;
esac