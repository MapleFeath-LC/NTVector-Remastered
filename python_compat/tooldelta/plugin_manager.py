# -*- coding: utf-8 -*-
"""插件管理器占位（对齐 ToolDelta ``tooldelta.plugin_manager``）。

Vector 侧插件由 C++ PluginManager 负责加载与更新，这里只提供市场插件
读取元数据所需的接口；真正的在线更新未实现。
"""

import sys


class _PluginManager(object):
    def __init__(self):
        self.plugin_datas = {}

    def get_all_plugin_datas(self):
        """返回已加载插件的元数据（插件名 -> 信息字典）。"""
        from .frame import all_plugins
        result = {}
        for name, plugin in all_plugins().items():
            result[name] = {
                "plugin-id": name,
                "name": name,
                "version": getattr(plugin, "version", (0, 0, 1)),
                "author": getattr(plugin, "author", ""),
                "description": getattr(plugin, "description", ""),
                "plugin-type": "classic",
            }
        return result

    def update_all_plugins(self, plugin_datas=None, *args, **kwargs):
        self._warn_unsupported("update_all_plugins")

    def update_plugin(self, *args, **kwargs):
        self._warn_unsupported("update_plugin")

    def _warn_unsupported(self, action):
        module = sys.modules.get("tooldelta")
        fmt = getattr(module, "fmts", None)
        message = "Vector 兼容层未实现在线插件更新: " + action
        if fmt is not None:
            fmt.print_war(message)
        else:
            sys.stderr.write(message + "\n")


plugin_manager = _PluginManager()
