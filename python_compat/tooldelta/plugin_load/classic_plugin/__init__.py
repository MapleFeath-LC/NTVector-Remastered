# -*- coding: utf-8 -*-
"""经典插件入口（对齐 ``tooldelta.plugin_load.classic_plugin``）。"""

from ... import event_cbs  # noqa: F401  （Lumelta 等插件从这里取 event_cbs）
from ...frame import Plugin, plugin_entry  # noqa: F401

__all__ = ["Plugin", "plugin_entry", "event_cbs"]
