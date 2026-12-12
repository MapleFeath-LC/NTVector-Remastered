# -*- coding: utf-8 -*-
"""第三方库按需导入。

策略（与计划一致）：
1. 先查已有位置：解释器自带 site-packages、插件自身目录、插件 data_path；
2. 全部缺失时才安装，且**安装到发起导入的插件自己的 data_path**；
3. 安装完成后刷新 import 缓存并重试标准查找。

安装动作由 ``sys.meta_path`` 末尾的 :class:`_DepsFinder` 触发：只有当
内置 finder / PathFinder 都找不到某个白名单顶层包时才会走到这里，
因此不会拖慢正常导入。
"""

import importlib
import importlib.abc
import importlib.machinery
import importlib.util
import os
import shutil
import subprocess
import sys
import threading
import time

# 允许自动安装的顶层包（只列市场插件实际使用 / 常见的纯 Python 包）
WHITELIST = frozenset([
    "requests",
    "websocket",
    "websockets",
    "numpy",
    "nbtlib",
    "PIL",
    "lupa",
    "pymysql",
    "msgpack",
    "lxml",
    "openpyxl",
    "xxhash",
    "pydantic",
    "aiohttp",
    "certifi",
    "urllib3",
    "charset_normalizer",
    "brotli",
    "brotlicffi",
    "idna",
    "yaml",
    "toml",
    "tomllib",
    "bcrypt",
    "Crypto",
    "cryptography",
    "qrcode",
    "pyzbar",
    "pytz",
    "tzlocal",
    "flask",
    "psutil",
    "mido",
    # 世界备份 / 世界交互 / 存档工具
    "bedrockworldoperator",
    "bedrockchunkdiff",
    "bsdiff4",
    "leveldb",
    # 其它市场插件
    "pypinyin",
    "regex",
    "python_socks",
    "wsaccel",
])

# 导入名 -> PyPI 发行名。不映射会装错包：
#   websocket 是 2011 年的遗留包（无 WebSocketConnectionClosedException），
#   市场插件需要的是 websocket-client。
PIP_NAMES = {
    "websocket": "websocket-client",
    "PIL": "Pillow",
    "yaml": "PyYAML",
    "Crypto": "pycryptodome",
    "pymysql": "PyMySQL",
    "brotli": "Brotli",
    "brotlicffi": "brotlicffi",
    "charset_normalizer": "charset-normalizer",
    "msgpack": "msgpack",
    "toml": "toml",
    "bedrockworldoperator": "bedrock-world-operator",
    "bedrockchunkdiff": "bedrock-chunk-diff",
    "python_socks": "python-socks",
}

# 只有源码包（需本地编译，内嵌环境里通常装不上）的包：只尝试预编译 wheel，
# 失败就快速跳过，避免卡住插件加载。
BINARY_ONLY = frozenset(["leveldb"])

# pip 索引：国内默认走清华镜像，失败后回退官方 PyPI；可用环境变量覆盖。
DEFAULT_INDEXES = (
    "https://mirrors.tuna.tsinghua.edu.cn/pypi/web/simple",
    "https://pypi.org/simple",
)


def index_urls():
    """本次要尝试的 pip 索引地址（保持顺序，去重）。"""
    override = os.environ.get("VECTOR_PIP_INDEX", "").strip()
    if override:
        return (override,)
    return DEFAULT_INDEXES


def pip_name(package):
    """把导入名换成正确的 PyPI 发行名。"""
    return PIP_NAMES.get(package, package)


# 已成功安装 / 已失败过的包（避免每次导入都重试）
_installed = set()
# 安装失败缓存：spec -> time.monotonic()。一次网络抖动不应让插件到重启前都无法重试。
_FAILED_TTL_SEC = 300
_failed = {}


def _recently_failed(spec_text, key):
    """调用方必须持有 _lock。TTL 内返回 True；过期条目顺手删除。"""
    now = time.monotonic()
    for k in (spec_text, key):
        t = _failed.get(k)
        if t is None:
            continue
        if now - t < _FAILED_TTL_SEC:
            return True
        _failed.pop(k, None)
    return False


_lock = threading.RLock()
_busy = set()

# 每个包一把安装锁：同类包的并发导入串行化，不同包互不阻塞。
# 全局 ``_lock`` 只保护集合读写，绝不在 pip 子进程运行期间持有。
_spec_locks = {}
_spec_locks_guard = threading.Lock()


def _spec_lock(spec):
    with _spec_locks_guard:
        lock = _spec_locks.get(spec)
        if lock is None:
            lock = threading.Lock()
            _spec_locks[spec] = lock
        return lock

_current_plugin = ""
_current_target = ""

_executable_ready = False
_site_ready = False
_marker = "python_compat.deps.finder"


def _log(msg):
    try:
        module = sys.modules.get("tooldelta")
        fmt = getattr(module, "fmts", None)
        if fmt is not None:
            fmt.print_war(msg)
            return
    except Exception:
        pass
    sys.stderr.write("[deps] " + msg + "\n")


def _exe_dir():
    """当前可执行文件所在目录（Windows 部署下 python312/ 就在它旁边）。"""
    try:
        return os.path.dirname(os.path.abspath(sys.executable))
    except Exception:
        return os.path.abspath(".")


def bundled_site_packages():
    """部署自带的 site-packages 绝对路径；不存在返回空串。"""
    if sys.platform != "win32":
        return ""
    path = os.path.join(_exe_dir(), "python312", "Lib", "site-packages")
    return path if os.path.isdir(path) else ""


def bundled_python():
    """部署自带的 python.exe 绝对路径；不存在返回空串。"""
    if sys.platform != "win32":
        return ""
    path = os.path.join(_exe_dir(), "python312", "python.exe")
    return path if os.path.isfile(path) else ""


def _looks_like_python_exe(path):
    if not path or not os.path.isfile(path):
        return False
    name = os.path.basename(path).lower()
    if sys.platform == "win32":
        return name.endswith(".exe") and ("python" in name or name.startswith("py"))
    # 非 Windows：解释器通常就叫 python / python3 / python3.12
    return name.startswith("python")


def fix_sys_executable():
    """把 ``sys.executable`` 指向可用的 Python 解释器。

    内嵌解释器里 ``sys.executable`` 往往指向 Program.exe，插件（尤其 pip 类）
    用它跑 ``-m pip`` 会失败。这里优先换成部署自带的 python312/python.exe。
    """
    global _executable_ready
    if _executable_ready:
        return sys.executable
    _executable_ready = True
    if _looks_like_python_exe(sys.executable):
        return sys.executable
    bundled = bundled_python()
    if bundled:
        sys.executable = bundled
    return sys.executable


def ensure_site_packages():
    """把部署自带的 site-packages 加进 ``sys.path``（Windows 专属）。

    内嵌解释器设置了 ``Py_NoSiteFlag``，且 MCP 模式下 sys.path 会被重建，
    不显式加入的话 requests 等库全部导入失败。
    """
    global _site_ready
    if _site_ready:
        return
    _site_ready = True
    site = bundled_site_packages()
    if site and site not in sys.path:
        sys.path.append(site)


def plugin_data_root():
    """插件数据根目录：与 ``make_data_path`` 用同一个常量，避免装错位置。"""
    try:
        from tooldelta.constants import TOOLDELTA_PLUGIN_DATA_DIR
        return str(TOOLDELTA_PLUGIN_DATA_DIR)
    except Exception:
        return os.environ.get("VECTOR_PLUGIN_DATA_DIR") or "./plugin_data"


def set_current_plugin(name, data_dir=None):
    """登记当前正在加载的插件，决定自动安装的目标目录。"""
    global _current_plugin, _current_target
    _current_plugin = str(name or "")
    if data_dir is None:
        if not _current_plugin:
            _current_target = ""
        else:
            data_dir = os.path.join(plugin_data_root(), _current_plugin)
    if data_dir:
        text = os.path.abspath(str(data_dir))
        try:
            if not os.path.isdir(text):
                os.makedirs(text)
        except OSError:
            pass
        if text not in sys.path:
            # 插件数据目录是可写目录，只能排在 sys.path 末尾，
            # 否则可被插件写入的同名模块会抢占 stdlib / 宿主模块。
            sys.path.append(text)
        _current_target = text
    else:
        _current_target = ""


def current_plugin():
    return _current_plugin


def current_target():
    """当前插件的第三方库安装目录（无插件上下文时为空串）。"""
    return _current_target


def _pip_env(target):
    env = dict(os.environ)
    # 安装目标不参与 PYTHONPATH：pip 自己就在部署的 stdlib 里
    env.pop("PYTHONPATH", None)
    env.pop("PYTHONHOME", None)
    env["PYTHONIOENCODING"] = "utf-8"
    env["PYTHONUNBUFFERED"] = "1"
    return env


_runner = None  # (kind, executable)，kind ∈ {"python", "uv", "pip", ""}


def _pip_runner():
    """挑选可用的安装器：解释器自带 pip > uv > 独立 pip 命令。"""
    global _runner
    if _runner is not None:
        return _runner
    exe = fix_sys_executable()
    if _looks_like_python_exe(exe):
        try:
            proc = subprocess.run(
                [exe, "-m", "pip", "--version"],
                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=60)
            if proc.returncode == 0:
                _runner = ("python", exe)
                return _runner
        except Exception:
            pass
    uv = shutil.which("uv")
    if uv:
        _runner = ("uv", uv)
        return _runner
    pip = shutil.which("pip") or shutil.which("pip3")
    _runner = ("pip", pip) if pip else ("", "")
    return _runner


def _run_pip(args, target, index_url=""):
    """调用 pip / uv pip；返回 (ok, output)。"""
    kind, exe = _pip_runner()
    if not exe:
        return False, "未找到可用的 pip 或 uv"
    if kind == "python":
        cmd = [exe, "-m", "pip"] + list(args)
    elif kind == "uv":
        cmd = [exe, "pip"] + list(args)
        interpreter = fix_sys_executable()
        if _looks_like_python_exe(interpreter):
            # 让 uv 按宿主解释器版本选 wheel，避免装到别的 Python 版本
            cmd += ["--python", interpreter]
    else:
        cmd = [exe] + list(args)
    if target:
        cmd += ["--target", target]
    if kind != "uv":
        cmd += ["--disable-pip-version-check", "--no-input"]
    if index_url:
        cmd += ["--index-url", index_url]
    try:
        proc = subprocess.Popen(
            cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
            env=_pip_env(target), cwd=os.path.abspath("."))
    except Exception as err:
        return False, str(err)
    try:
        out = proc.communicate(timeout=180)[0]
    except Exception:
        try:
            proc.kill()
        except Exception:
            pass
        return False, "pip install timeout"
    text = out.decode("utf-8", "replace") if out else ""
    return proc.returncode == 0, text


_pip_lock = threading.Lock()


def _ensure_pip():
    """确认有可用的安装器；解释器缺 pip 时先尝试 ensurepip。"""
    global _runner
    with _pip_lock:
        if _pip_runner()[1]:
            return True
        exe = fix_sys_executable()
        if not _looks_like_python_exe(exe):
            return False
        try:
            subprocess.call([exe, "-m", "ensurepip", "--upgrade"],
                            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        except Exception:
            pass
        _runner = None
        return bool(_pip_runner()[1])


def ensure(package, version=None):
    """确保 ``package`` 可导入；缺失时安装到当前插件 data_path。"""
    spec_text = pip_name(package) if not version else "%s==%s" % (pip_name(package), version)
    key = spec_text.lower()
    with _lock:
        if spec_text in _installed or key in _installed:
            return True
        if _recently_failed(spec_text, key):
            return False
    # pip 可能跑满 180s×2，绝不能在这期间持有全局锁：同类包用专属锁串行化，
    # 其余包的 ensure / require / finder 不受影响。
    with _spec_lock(key):
        with _lock:
            if spec_text in _installed or key in _installed:
                return True
            if _recently_failed(spec_text, key):
                return False
            target = _current_target
        if not target:
            # 没有插件上下文（例如宿主启动阶段）时不做安装，也不缓存失败，
            # 等插件开始加载后再重试。
            return False
        if not _ensure_pip():
            with _lock:
                now = time.monotonic()
                _failed[spec_text] = now
                _failed[key] = now
            _log("目标解释器没有可用的 pip: " + fix_sys_executable())
            return False
        args = ["install", spec_text]
        if pip_name(package).lower() in BINARY_ONLY:
            args += ["--only-binary", ":all:"]
        ok, output = False, ""
        for index_url in index_urls():
            ok, output = _run_pip(args, target, index_url)
            if ok:
                break
        if not ok:
            with _lock:
                now = time.monotonic()
                _failed[spec_text] = now
                _failed[key] = now
            _log("安装失败: " + spec_text + "\n" + output[-800:])
            return False
        with _lock:
            _installed.add(spec_text)
            _installed.add(key)
            _failed.pop(spec_text, None)
            _failed.pop(key, None)
        if target not in sys.path:
            # 安装目标位于插件可写目录，追加到末尾避免抢占 stdlib。
            sys.path.append(target)
        importlib.invalidate_caches()
        return True


def upgrade(package):
    """强制安装 / 升级到最新版；返回是否成功。"""
    target = _current_target
    name = pip_name(package)
    if not target:
        return False
    if not _ensure_pip():
        _log("目标解释器没有可用的 pip: " + fix_sys_executable())
        return False
    args = ["install", name, "--upgrade"]
    if name.lower() in BINARY_ONLY:
        args += ["--only-binary", ":all:"]
    ok, output = False, ""
    for index_url in index_urls():
        ok, output = _run_pip(args, target, index_url)
        if ok:
            break
    if not ok:
        _log("升级失败: " + name + "\n" + output[-800:])
        return False
    if target not in sys.path:
        # 安装目标位于插件可写目录，追加到末尾避免抢占 stdlib。
        sys.path.append(target)
    importlib.invalidate_caches()
    return True


def require(mapping):
    """对齐 pip 插件的 ``require({pip 名: 导入名})`` 语义。

    市场插件里的写法是 ``pip.require({"bedrock-world-operator":
    "bedrockworldoperator"})``：键是 PyPI 发行名，值是导入名。
    """
    if isinstance(mapping, str):
        mapping = {mapping: mapping}
    elif isinstance(mapping, list):
        mapping = {name: name for name in mapping}
    result = True
    for package_name, module_name in dict(mapping).items():
        try:
            if importlib.util.find_spec(module_name) is not None:
                continue
        except (ImportError, AttributeError, ValueError):
            pass
        if not ensure(package_name):
            result = False
    return result


class _DepsFinder(importlib.abc.MetaPathFinder):
    """最后一道 finder：白名单包缺失时按需安装后重新查找。"""

    def __init__(self):
        self._name = _marker

    def find_spec(self, fullname, path=None, target=None):
        head = fullname.split(".")[0]
        if head not in WHITELIST:
            return None
        # check-add 必须原子：两个线程同时 miss 会重复跑 pip
        with _lock:
            if head in _busy:
                return None
            _busy.add(head)
        try:
            ok = ensure(head)
        finally:
            with _lock:
                _busy.discard(head)
        if not ok:
            return None
        try:
            return importlib.machinery.PathFinder.find_spec(fullname, path)
        except Exception:
            return None


def install():
    """安装依赖钩子（幂等）。"""
    ensure_site_packages()
    fix_sys_executable()
    for finder in sys.meta_path:
        if getattr(finder, "_name", "") == _marker:
            return True
    sys.meta_path.append(_DepsFinder())
    return True


def install_plugin_path(name, plugin_root=None, data_dir=None):
    """插件导入前置：登记安装目录并把插件自身目录加入 sys.path。"""
    if plugin_root:
        text = os.path.abspath(str(plugin_root))
        if os.path.isdir(text) and text not in sys.path:
            # 插件目录可写，不能抢占 stdlib 优先级
            sys.path.append(text)
    set_current_plugin(name, data_dir)
