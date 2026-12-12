# -*- coding: utf-8 -*-
"""格式与日志输出（对齐 ToolDelta ``tooldelta.fmts``）。

所有输出优先走宿主的 ``engine.message``（进游戏聊天/控制台）；
宿主不可用时退回 stdout/stderr（保留原实现的流向：error/warning 走 stderr），
便于脱离宿主做离线单测。
"""

import sys

from ._runtime import engine_module


class _Fmt(object):
    def __init__(self):
        self.prefix = "[Vectorbuild]"

    def _emit(self, tag, msg, fallback_stream):
        eng = engine_module()
        line = tag + " " + str(msg)
        if eng is not None and hasattr(eng, "message"):
            eng.message(line)
        else:
            fallback_stream.write(line + "\n")

    def print_inf(self, msg):
        self._emit("[INFO]", msg, sys.stdout)

    def print_error(self, msg):
        self._emit("[ERROR]", msg, sys.stderr)

    def print_warning(self, msg):
        self._emit("[WARN]", msg, sys.stderr)

    def print_success(self, msg):
        self._emit("[OK]", msg, sys.stdout)

    def print_debug(self, msg):
        pass  # debug suppressed by default


fmts = _Fmt()
