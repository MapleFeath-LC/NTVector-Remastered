# -*- coding: utf-8 -*-
"""转发到 ``tooldelta.event_cbs``（兼容旧导入路径）。"""

from ...event_cbs import *  # noqa: F401,F403
from ... import event_cbs as _event_cbs

__all__ = [name for name in dir(_event_cbs) if not name.startswith("_")]
