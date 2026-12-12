# -*- coding: utf-8 -*-
"""通用工具（对齐 ToolDelta ``tooldelta.utils``）。

注意与 :mod:`tooldelta_framework.game_utils` 的区别：
``game_utils`` 是**游戏数据查询**，``utils`` 是**通用编程辅助**（线程、休眠等）。

收录口径：**只加纯 Python、且宿主 C 层没有等价能力的函数**。ToolDelta 的
``game_utils`` 里另有 ``sendcmd``/``sendwocmd``/``sendwscmd``/``sendPacket`` 等同名
方法，那些在 Vector 由 ``GameCtrl``（``game_ctrl.py``，底层是 C 扩展）提供，属
「底层已有」—— 本模块**不重复实现**，按名取用即可。
"""

import json as _json
import os as _os
import re as _re
import threading
import time as _time
import uuid as _uuid
from concurrent.futures import ThreadPoolExecutor as _ThreadPool
from functools import partial as _partial

from .._runtime import string_types, integer_types  # noqa: F401  （对外转出，兼容旧引用）
from ..fmts import fmts
from .chatbar_lock import ChatbarLock, ChatbarLockError, chatbar_lock_list  # noqa: F401

__all__ = [
    "string_types", "integer_types",
    "thread_func", "sleep", "get_time",
    "simple_assert", "try_convert", "try_int",
    "fuzzy_match", "split_list", "fill_list_index",
    "remove_mc_color_code", "to_plain_name", "to_player_selector",
    "create_result_cb", "parse_uuid", "validate_uuid",
    "DesperateFuncClass", "create_desperate_attr_class",
    "ChatbarLock", "ChatbarLockError", "chatbar_lock_list",
    "simple_fmt", "paginate", "thread_gather",
    "read_from_plugin", "write_to_plugin",
]

# Bedrock 颜色代码：§ 后跟任意一个字符（与 ToolDelta 的 ``MC_COLOR_CODE_REG`` 同）
MC_COLOR_CODE_REG = _re.compile("§.")


def _log_error(module_name, error):
    """把工作线程内的异常送到 fmts，避免异常在后台线程里无声丢失。"""
    try:
        fmts.print_error("[" + module_name + "] " + str(error))
    except Exception:
        pass


class _ThreadManager(object):
    """后台线程登记器：daemon=True 保证进程可正常退出，列表用于观察存活线程。"""

    def __init__(self):
        self._threads = []
        self._lock = threading.Lock()

    def _clean(self):
        with self._lock:
            self._threads = [t for t in self._threads if t.is_alive()]

    def start(self, func, *args, **kwargs):
        def _wrapper():
            try:
                func(*args, **kwargs)
            except ChatbarLockError:
                # 玩家重复触发聊天栏菜单：已经提示过，不算错误
                pass
            except Exception as e:
                _log_error("thread", e)
            finally:
                # 线程结束时从跟踪列表移除自己。
                # （原实现此处为 `if self in getattr(func, "_thread_mgr", None)`：
                #  func 上从未设置过该属性，`in None` 每次必抛 TypeError，
                #  在 finally 块内吞掉清理逻辑并污染 stderr）
                with self._lock:
                    self._threads = [t for t in self._threads
                                     if t is not threading.current_thread()]
        t = threading.Thread(target=_wrapper)
        t.daemon = True
        with self._lock:
            self._threads.append(t)
        t.start()
        return t


_thread_mgr = _ThreadManager()


def thread_func(fn=None, usage=None, thread_level=None):
    """装饰器：把被装饰函数放到后台线程执行。

    支持 ``@thread_func``、``@thread_func()`` 与
    ``@thread_func("用途")`` / ``@thread_func(usage=...)`` 三种写法。
    """

    def _decorate(func):
        def wrapper(*args, **kwargs):
            _thread_mgr.start(func, *args, **kwargs)
        wrapper.__name__ = getattr(func, "__name__", "thread_func")
        wrapper.__doc__ = getattr(func, "__doc__", None)
        wrapper.__module__ = getattr(func, "__module__", __name__)
        wrapper.__compat_thread_func__ = True
        return wrapper

    if callable(fn):
        return _decorate(fn)
    return _decorate


def sleep(seconds):
    """睡眠指定秒数。"""
    _time.sleep(float(seconds))


def get_time():
    """当前 Unix 时间戳（秒）。"""
    return _time.time()


# ---------------------------------------------------------------------------
# 通用辅助函数（对齐 ToolDelta ``tooldelta.utils.basic``）
# ---------------------------------------------------------------------------


def simple_assert(cond, exc):
    """相当于 ``assert cond, exc``，但可自定义抛出的异常类型。"""
    if not cond:
        raise exc


def try_convert(arg, factory):
    """尝试 ``factory(arg)``，任何异常都返回 None（不吞掉正常返回的假值）。

    >>> try_convert("4.5", float)
    4.5
    >>> print(try_convert("3", bool))
    None      # bool("3") 为 True... 见下方实现说明
    """
    try:
        return factory(arg)
    except Exception:
        return None


# 注意：ToolDelta 文档里 ``try_convert("3", bool)`` 声称返回 None，但
# ``bool("3")`` 实际是 True（不发异常）⇒ 该 doctest 本身是错的，此处不复制注释中的
# 错误示例，只保留「异常即 None」这一条真实语义。
try_int = _partial(try_convert, factory=int)
"""尝试转成 int，失败返回 None。"""


def fuzzy_match(lst, sub, ignore_caps=True):
    """在字符串列表里做子串模糊匹配（默认忽略大小写），返回匹配到的元素列表。"""
    if ignore_caps:
        low = sub.lower()
        return [i for i in lst if low in i.lower()]
    return [i for i in lst if sub in i]


def split_list(lst, length):
    """把列表按 ``length`` 切成若干块。"""
    return [lst[i:i + length] for i in range(0, len(lst), length)]


def fill_list_index(lst, default):
    """用 ``default`` 的尾部把 ``lst`` 补到 ``len(default)``（原地扩写，不返回新表）。

    ``lst`` 比 ``default`` 长时不做任何事（不截断）。
    """
    if len(lst) < len(default):
        lst.extend(default[len(lst):])


def remove_mc_color_code(string):
    """去掉全部 Bedrock 颜色代码（``§x``）。"""
    return MC_COLOR_CODE_REG.sub("", string)


def to_plain_name(name):
    """把带颜色代码与称号的显示名还原成原始玩家名。

    例：``§a<花语龙吟>PLAYER_NAME§r§f`` -> ``PLAYER_NAME``
    """
    if "§" in name:
        name = remove_mc_color_code(name)
    if ">" not in name:
        return name
    return name[name.index(">") + 1:]


def to_player_selector(playername):
    """玩家名 -> 目标选择器；入参已是选择器（``@`` 开头）时原样返回，不重复套。

    >>> to_player_selector("123坐端正")
    '@a[name="123坐端正"]'
    """
    if not playername.startswith("@"):
        return '@a[name="%s"]' % playername
    return playername


def create_result_cb(typechecker=object):
    """返回一对 ``(getter, setter)``，用于跨线程等待一次回调结果。

    ``typechecker`` 仅起标注作用（运行时不校验），保持与 ToolDelta 相同的签名，
    调用方按 ``getter, setter = create_result_cb(str)`` 使用。

    ``getter(timeout)`` 超时后仍会返回当前 ``ret[0]``（默认 None）——
    这与原实现一致：``Lock.acquire(timeout=)`` 返回 False 时不做特殊处理。
    """
    ret = [None]
    lock = threading.Lock()
    lock.acquire()

    def getter(timeout=60.0):
        """timeout=-1 视为一直等待。"""
        lock.acquire(timeout=timeout)
        return ret[0]

    def setter(s):
        ret[0] = s
        lock.release()

    return getter, setter


def parse_uuid(ud):
    """str / bytes / UUID 统一转成 ``uuid.UUID``。"""
    if isinstance(ud, _uuid.UUID):
        return ud
    if isinstance(ud, str):
        return _uuid.UUID(ud)
    if isinstance(ud, bytes):
        return _uuid.UUID(bytes=ud)
    raise ValueError("Invalid UUID type: " + type(ud).__name__)


def validate_uuid(ud):
    """str / bytes / UUID 统一转成标准字符串形式。"""
    if isinstance(ud, str):
        return ud
    if isinstance(ud, _uuid.UUID):
        return str(ud)
    if isinstance(ud, bytes):
        return str(_uuid.UUID(bytes=ud))
    raise ValueError("Invalid UUID type: " + type(ud).__name__)


class DesperateFuncClass(object):
    """已弃用对象的基类：首次访问任意属性时打印一次弃用告警。"""

    def __init__(self):
        self._desperate_warn = False

    def __getattribute__(self, attr):
        if not object.__getattribute__(self, "_desperate_warn"):
            object.__setattr__(self, "_desperate_warn", True)
            # ToolDelta 用 fmts.print_war；Vector 的 fmts 只有 print_warning
            fmts.print_warning(type(self).__name__ + " 已被弃用。请查看文档以使用新方法。")
        return object.__getattribute__(self, attr)


def create_desperate_attr_class(class_name, attrs):
    """由一组函数/对象动态造一个「已弃用」的类实例（保留旧 API 名以便迁移）。"""
    members = {}
    for f in attrs:
        if callable(f) and hasattr(f, "__name__"):
            members[f.__name__] = staticmethod(f)
        else:
            members[type(f).__name__] = f
    return type(class_name, (DesperateFuncClass,), members)()


def simple_fmt(repls, fmt):
    """把 ``fmt`` 里的占位符按 ``repls`` 逐个替换（ToolDelta 的极简格式化）。

    >>> simple_fmt({"[玩家名]": "Steve"}, "你好, [玩家名]")
    '你好, Steve'
    """
    result = str(fmt)
    for key, value in dict(repls or {}).items():
        result = result.replace(str(key), str(value))
    return result


def paginate(total, per_page, page):
    """按 1 起始页码分页，返回 ``(总页数, 起始下标, 结束下标)``（下标均为 1 起始）。"""
    total = max(0, int(total))
    per_page = max(1, int(per_page))
    page = max(1, int(page))
    total_pages = (total + per_page - 1) // per_page
    if total_pages == 0:
        return 0, 0, 0
    page = min(page, total_pages)
    start = (page - 1) * per_page + 1
    end = min(page * per_page, total)
    return total_pages, start, end


def thread_gather(tasks):
    """并发执行 ``[(func, args_tuple), ...]``，按输入顺序返回结果。"""
    tasks = list(tasks or [])
    if not tasks:
        return []
    with _ThreadPool(max_workers=min(32, len(tasks))) as pool:
        futures = [pool.submit(func, *tuple(args or ())) for func, args in tasks]
        return [future.result() for future in futures]


def _plugin_data_file(plugin_name, file_name):
    """``plugin_data/<插件>/<文件名>.json`` 的绝对路径。

    入参来自插件（可能含第三方数据）：绝对路径 / 盘符 / ``..`` 段原样拼接会逃出
    ``plugin_data``（例如 ``../other/x`` 改写别的插件的文件）。只放行「不含 ``..``
    的相对段」，并在规范化后复核结果仍在该插件目录内。
    """
    from ..constants import TOOLDELTA_PLUGIN_DATA_DIR
    if not isinstance(plugin_name, str):
        plugin_name = getattr(plugin_name, "name", str(plugin_name))
    name = str(file_name)
    if not name.endswith(".json"):
        name += ".json"
    for raw in (plugin_name, name):
        if not raw or raw in (".", "..") or _os.path.isabs(raw) or ":" in raw:
            raise ValueError(f"invalid plugin data name: {raw!r}")
        if any(seg in ("", ".", "..") for seg in _re.split(r"[\\/]", raw)):
            raise ValueError(f"invalid plugin data name: {raw!r}")
    plugin_dir = _os.path.join(str(TOOLDELTA_PLUGIN_DATA_DIR), plugin_name)
    path = _os.path.join(plugin_dir, name)
    root = _os.path.normcase(_os.path.abspath(plugin_dir))
    full = _os.path.normcase(_os.path.abspath(path))
    if full != root and not full.startswith(root + _os.sep):
        raise ValueError(f"plugin data path escapes plugin dir: {file_name!r}")
    return path


def read_from_plugin(plugin_name, file_name, default=None):
    """读取插件数据目录里的 JSON 文件；不存在或损坏时返回 ``default``。"""
    path = _plugin_data_file(plugin_name, file_name)
    try:
        with open(path, "r", encoding="utf-8") as f:
            return _json.load(f)
    except Exception:
        return default


def write_to_plugin(plugin_name, file_name, data, indent=4):
    """把 ``data`` 以 JSON 写入插件数据目录（目录不存在时自动创建）。"""
    path = _plugin_data_file(plugin_name, file_name)
    _os.makedirs(_os.path.dirname(path), exist_ok=True)
    with open(path, "w", encoding="utf-8") as f:
        _json.dump(data, f, ensure_ascii=False, indent=indent)


# ---- 子模块与线程工具 ----
from .tooldelta_thread import (  # noqa: E402
    ToolDeltaThread,
    ThreadExit,
    createThread,
    create_thread,
)
from . import (  # noqa: E402
    cfg,
    cfg_meta,
    mc_translator,
    packet_transition,
    safe_json,
    sys_args,
    tempjson,
    timer_events,
    urlmethod,
)


def waitMsg(player_name, timeout=10):
    """等待指定玩家发言，返回消息文本（失败返回 None）。"""
    from ..game_utils import utils as _game_utils
    return _game_utils.waitMsg(player_name, timeout)

