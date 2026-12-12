# -*- coding: utf-8 -*-
"""日志转发到游戏。

把 Python 侧日志（``tooldelta.fmts`` 的 INFO / WARN / ERROR / OK）通过
``engine.message`` 同步到游戏聊天，可按级别过滤、限速、去重。

说明：只在 Python 层拦截 ``fmts._Fmt._write``。宿主 C++ Logger 的输出不经过
Python，本插件捕获不到（那部分仍只出现在控制台）。
"""

import queue
import re
import threading
import time
from collections import deque

import engine
from tooldelta import Plugin, cfg, fmts, plugin_entry

_API_NAME = "log_feed"
_API_VERSION = (1, 0, 0)

_TAG_RE = re.compile(r"^\s*\[(INFO|ERROR|WARN|OK|SUCCESS|DEBUG)\]\s*")
_ANSI_RE = re.compile(r"\x1b\[[0-9;?]*[ -/]*[@-~]")
_CTRL_RE = re.compile(r"[\x00-\x08\x0b-\x1f\x7f]")

_LEVELS = ("ERROR", "WARN", "INFO", "OK", "PLAIN")


def _level_of(text):
    """从日志行前缀解析级别；无标签按 PLAIN 处理。"""
    match = _TAG_RE.match(text)
    if match is None:
        return "PLAIN"
    level = match.group(1)
    if level == "SUCCESS":
        level = "OK"
    return level


def _clean_text(text, max_chars):
    """去掉 ANSI/控制字符，压成单行并按字符数/字节数截断。"""
    text = _ANSI_RE.sub("", str(text))
    text = text.replace("\r\n", " ").replace("\n", " ").replace("\r", " ")
    text = _CTRL_RE.sub(" ", text)
    text = " ".join(text.split())
    if len(text) > max_chars:
        text = text[:max_chars].rstrip() + "..."
    raw = text.encode("utf-8")
    # 聊天包按 UTF-8 字节计：中文按字符数截断后仍可能超长，这里再兜一层。
    if len(raw) > 600:
        text = raw[:600].decode("utf-8", "ignore").rstrip() + "..."
    return text


class LogRelayPlugin(Plugin):
    name = "日志转发到游戏"
    author = "Vector"
    version = (1, 0, 0)
    description = "把 Python 侧日志按级别同步到游戏聊天（engine.message）"

    def __init__(self, frame):
        super().__init__(frame)
        std_cfg = {
            "是否启用": bool,
            "转发级别": cfg.JsonList(str),
            "发送者名字": str,
            "发送间隔(毫秒)": int,
            "相同内容去重(秒)": int,
            "单条最大字符数": int,
            "是否转发无等级标签的输出": bool,
        }
        default_cfg = {
            "是否启用": True,
            "转发级别": ["ERROR", "WARN", "INFO", "OK"],
            "发送者名字": "Vector",
            "发送间隔(毫秒)": 500,
            "相同内容去重(秒)": 3,
            "单条最大字符数": 200,
            "是否转发无等级标签的输出": False,
        }
        self.cfg_data, _ = cfg.get_plugin_config_and_version(
            self.name, std_cfg, default_cfg, self.version
        )
        self.enabled = bool(self.cfg_data["是否启用"])
        self.levels = set()
        for item in self.cfg_data["转发级别"]:
            text = str(item).strip().upper()
            if text in _LEVELS:
                self.levels.add(text)
        self.sender = str(self.cfg_data["发送者名字"])
        self.interval = max(0, min(10000, int(self.cfg_data["发送间隔(毫秒)"]))) / 1000.0
        self.dedup_sec = max(0, min(60, int(self.cfg_data["相同内容去重(秒)"])))
        self.max_chars = max(20, min(500, int(self.cfg_data["单条最大字符数"])))
        self.forward_plain = bool(self.cfg_data["是否转发无等级标签的输出"])

        self._lock = threading.Lock()
        self._lines = deque(maxlen=1000)
        self._seq = 0
        self._queue = queue.Queue(maxsize=64)
        self._stop = threading.Event()
        self._last_text = ""
        self._last_time = 0.0
        self._dropped = 0

        # 钩子必须装在类上：游戏内控制台命令等插件会临时替换同一个方法，
        # 装在实例上会被它们的类级补丁覆盖，导致转发失效。
        if self._install_hook():
            self.print_inf(
                "日志转发已启用，级别: %s（仅 Python 侧日志）"
                % ",".join([lv for lv in _LEVELS if lv in self.levels])
            )
        else:
            self.print_err("日志转发安装失败：找不到 fmts._Fmt._write")

        self._worker = threading.Thread(target=self._sender_loop)
        self._worker.daemon = True
        self._worker.start()
        self.ListenFrameExit(self._on_frame_exit)

    # ---------------- 钩子 ----------------
    def _install_hook(self):
        fmt_cls = getattr(fmts, "_Fmt", None)
        if not isinstance(fmt_cls, type):
            fmt_cls = type(fmts)
        original = getattr(fmt_cls, "_write", None)
        if not callable(original):
            return False
        if getattr(original, "_vector_log_relay", False):
            # 热重载：钩子已在类上，沿用即可（钩子每次按插件名取当前实例）。
            return True
        try:
            from tooldelta import frame as frame_mod
        except Exception:
            return False
        plugin_name = self.name

        def relay_write(fmt_self, content, fallback_stream):
            try:
                plugin = frame_mod.get_plugin(plugin_name)
                if plugin is not None:
                    plugin._on_output(content)
            except Exception:
                pass
            return original(fmt_self, content, fallback_stream)

        relay_write._vector_log_relay = True
        fmt_cls._write = relay_write
        return True

    def _on_output(self, content):
        """所有 fmts 输出都会经过这里：先记环形缓冲，再按配置入队发送。"""
        text = str(content)
        level = _level_of(text)
        now = time.strftime("%H:%M:%S")
        with self._lock:
            self._seq += 1
            seq = self._seq
            self._lines.append({
                "seq": seq,
                "time": now,
                "level": level,
                "text": text,
            })
        if not self.enabled:
            return
        if level not in self.levels:
            return
        if level == "PLAIN" and not self.forward_plain:
            return
        cleaned = _clean_text(text, self.max_chars)
        if not cleaned:
            return
        try:
            self._queue.put_nowait(cleaned)
        except queue.Full:
            # 队列满时丢最旧的一条，保证日志线程永不阻塞。
            try:
                self._queue.get_nowait()
                self._dropped += 1
            except queue.Empty:
                pass
            try:
                self._queue.put_nowait(cleaned)
            except queue.Full:
                self._dropped += 1

    # ---------------- 发送线程 ----------------
    def _sender_loop(self):
        from tooldelta import frame as frame_mod
        registered = False
        while not self._stop.is_set():
            if not registered:
                # plugin_entry 在构造函数返回后才登记，装载期间不能判为已卸载。
                registered = frame_mod.get_plugin(self.name) is self
            elif frame_mod.get_plugin(self.name) is not self:
                return   # 已被热重载/卸载，旧线程退出
            try:
                text = self._queue.get(timeout=0.5)
            except queue.Empty:
                continue
            now = time.monotonic()
            # 相同内容短时间内重复：丢弃（如插件在循环里刷同一条错误）。
            if text == self._last_text and now - self._last_time < self.dedup_sec:
                continue
            wait = self.interval - (now - self._last_time)
            if self._last_time > 0.0 and wait > 0:
                # 限速放在发送线程里，不影响任何打日志的线程。
                time.sleep(wait)
            try:
                engine.message(self.sender, text)
            except Exception:
                # 未进服 / 断线：直接丢弃，不缓存，避免进服瞬间补发旧日志。
                pass
            self._last_text = text
            self._last_time = time.monotonic()

    def _on_frame_exit(self, _event=None):
        self._stop.set()

    # ---------------- 供网页控制台读取的 API ----------------
    def snapshot_since(self, seq):
        with self._lock:
            return [dict(item) for item in self._lines if item["seq"] > seq]

    def current_seq(self):
        with self._lock:
            return self._seq

    def buffered(self, limit=200):
        with self._lock:
            items = list(self._lines)
        if limit > 0:
            items = items[-limit:]
        return items


entry = plugin_entry(LogRelayPlugin, _API_NAME, _API_VERSION)
