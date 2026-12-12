# -*- coding: utf-8 -*-
"""后台线程工具（对齐 ToolDelta ``tooldelta.utils.tooldelta_thread``）。"""

import sys
import threading
import traceback


class ThreadExit(SystemExit):
    """在线程内抛出以静默结束线程。"""


class ToolDeltaThread(threading.Thread):
    """与 ToolDelta 同名同签名的轻量线程封装。

    ``thread_level`` / ``usage`` 仅作为兼容参数保留。
    """

    SYSTEM = 2
    NORMAL = 1
    LOW = 0

    def __init__(self, target=None, args=(), kwargs=None, name=None,
                 usage=None, thread_level=None, daemon=True):
        self.usage = usage
        self.thread_level = thread_level
        threading.Thread.__init__(self, target=target, args=tuple(args or ()),
                                  kwargs=kwargs or {}, name=name, daemon=daemon)
        self._stop_event = threading.Event()

    def stop(self):
        self._stop_event.set()

    def stopping(self):
        return self._stop_event.is_set()

    def run(self):
        try:
            threading.Thread.run(self)
        except ThreadExit:
            pass
        except SystemExit:
            pass
        except Exception:
            sys.stderr.write("线程 %s 执行异常:\n" % self.name)
            traceback.print_exc()
            sys.stderr.flush()


createThread = ToolDeltaThread


def create_thread(func, args=(), **kwargs):
    t = ToolDeltaThread(target=func, args=args, **kwargs)
    t.start()
    return t
