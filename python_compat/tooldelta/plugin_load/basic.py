# -*- coding: utf-8 -*-
"""插件元数据（对齐 ToolDelta ``plugin_load.basic``）。"""

import os
from typing import Callable

# 插件出错回调：``(插件名, 异常) -> None``（对齐 ToolDelta ``ON_ERROR_CB``）
ON_ERROR_CB = Callable[[str, Exception], None]


class PluginRegData(object):
    """插件注册信息。

    ToolDelta 1.3.7 的调用方式是 ``PluginRegData(plugin_id, plugin_data)``，
    其中 ``plugin_data`` 是从市场拿到的字典；旧版按关键字构造同样兼容。
    """

    def __init__(self, plugin_id="", plugin_data=None, version=None, path="",
                 name="", pre_plugins=None, plugin_type="classic", **kwargs):
        data = {}
        if isinstance(plugin_data, dict):
            data = plugin_data
        elif plugin_data is not None and version is None:
            # 兼容旧式位置参数 PluginRegData(id, version, path, ...)
            version = plugin_data

        plugin_id = str(data.get("plugin-id", plugin_id) or plugin_id)
        self.plugin_id = plugin_id
        self.plugin_version = version if version is not None else data.get(
            "version", (0, 0, 1))
        self.version = self.plugin_version
        self.plugin_path = str(path or data.get("path", ""))
        self.path = self.plugin_path
        self.plugin_name = str(name or data.get("name", "") or plugin_id
                               or os.path.basename(self.plugin_path))
        self.name = self.plugin_name
        self.pre_plugins = pre_plugins or data.get("pre-plugins", {})
        self.plugin_type = str(plugin_type or data.get("plugin-type", "classic"))
        self.author = data.get("author", "")
        self.description = data.get("description", "")
        self.plugin_data = data
        for key, value in kwargs.items():
            setattr(self, key, value)

    def __repr__(self):
        return "PluginRegData(id=%r, version=%r)" % (
            self.plugin_id, self.plugin_version)


def plugin_is_enabled(plugin_path):
    """目录名是否启用（``+disabled`` 后缀表示禁用）。"""
    name = os.path.basename(os.path.normpath(str(plugin_path)))
    return not name.endswith("+disabled")


__all__ = ["ON_ERROR_CB", "PluginRegData", "plugin_is_enabled"]
