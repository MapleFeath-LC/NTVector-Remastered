# -*- coding: utf-8 -*-
"""轻量定时事件调度器（对齐 ToolDelta ``utils.timer_events`` 的常用能力）。"""

import threading
import time
import traceback

_events = []
_lock = threading.Lock()
# 事件登记 / 唤醒信号：装饰器侧 set()，调度线程精确睡到「下一个到期时刻」，
# 不再固定 0.2s 空转（长时间挂机时空闲唤醒次数由 5 次/秒降为 0）。
_wake = threading.Event()
_gen = 0             # 事件表代数（受 _lock 保护）；用于避免「刚清信号又漏掉新登记」
_thread = None
_last_run = {}
_started = False
_resolved = {}       # id(func) -> (插件键, 绑定方法)：免掉每个 tick 重扫插件 MRO


def _invoke(func):
    """调用定时函数；实例方法（含叠加装饰器）落到已加载的插件实例上。"""
    name = getattr(func, "__name__", "")
    try:
        from ..frame import all_plugins
        plugins = list(all_plugins().items())
    except Exception:
        plugins = []

    # 已解析过的绑定方法直接复用：稳态下每 tick 只做一次 dict 比较，
    # 不再对每个定时任务遍历所有插件的 MRO。插件被卸载/重载后
    # all_plugins() 里取到的实例不同，缓存自然失效并重扫。
    cached = _resolved.get(id(func))
    if cached is not None:
        key, bound, owner = cached
        hit = None
        for pkey, plugin in plugins:
            if pkey == key:
                hit = plugin
                break
        if hit is owner:
            bound()
            return
        _resolved.pop(id(func), None)

    for key, plugin in plugins:
        for klass in type(plugin).__mro__:
            if klass.__dict__.get(name) is func:
                bound = getattr(plugin, name, None)
                if bound is not None:
                    _resolved[id(func)] = (key, bound, plugin)
                    bound()
                return

    code = getattr(func, "__code__", None)
    argnames = getattr(code, "co_varnames", ())
    is_method = (argnames and argnames[0] == "self") or getattr(
        func, "__compat_thread_func__", False)
    if is_method:
        # 插件实例尚未创建，等下一轮
        return
    func()


def _report_exception():
    """异常要进游戏日志：stderr 在打包/无控制台环境下不可见。"""
    text = traceback.format_exc()
    try:
        from ..fmts import fmts
        fmts.print_err("[timer_event] 定时任务异常:\n" + text)
    except Exception:
        import sys
        sys.stderr.write("[timer_event] 定时任务异常:\n" + text)
        sys.stderr.flush()


def _runner():
    while True:
        with _lock:
            snapshot = list(_events)
            gen = _gen
        now = time.time()
        next_due = None
        for interval, func in snapshot:
            key = id(func)
            last = _last_run.get(key, 0.0)
            if now - last >= interval:
                _last_run[key] = now
                try:
                    _invoke(func)
                except SystemExit:
                    pass
                except Exception:
                    _report_exception()
            else:
                due = last + interval
                if next_due is None or due < next_due:
                    next_due = due

        with _lock:
            if gen != _gen:
                continue    # 期间有新登记：立刻重算，别睡到旧的下一个到期时刻
        if not snapshot:
            # 当前没有任何定时事件：一直睡到有人登记（不空转）
            _wake.wait()
            _wake.clear()
            continue
        delay = 0.0 if next_due is None else max(0.0, next_due - time.time())
        _wake.wait(delay)
        _wake.clear()


def _ensure_runner():
    global _thread
    if _thread is not None and _thread.is_alive():
        return
    _thread = threading.Thread(target=_runner, name="VectorTimerEvent", daemon=True)
    _thread.start()


def start():
    """插件 preload 完成后启动调度线程（避免 on_inject 前的空窗期报错）。"""
    global _started
    _started = True
    _ensure_runner()
    _wake.set()


def timer_event(interval, name=None):
    """装饰器：每 ``interval`` 秒执行一次被装饰函数。"""

    def _decorator(func):
        global _gen
        with _lock:
            _events.append((float(interval), func))
            _gen += 1
        _wake.set()     # 让调度线程按新的到期时刻重新安排
        if _started:
            _ensure_runner()
        return func

    return _decorator
