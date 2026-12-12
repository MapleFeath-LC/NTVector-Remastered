# -*- coding: utf-8 -*-
"""插件加载异常（对齐 ToolDelta ``plugin_load.exceptions``）。

市场插件会在 ``try/except`` 里按真实 ToolDelta 的异常类型判断，
因此这里的继承关系与构造函数签名必须保持一致：
``PluginAPINotFoundError`` / ``PluginAPIVersionError`` 是
``ModuleNotFoundError`` 的子类，``PluginSkip`` 是 ``EOFError`` 的子类。
"""


class PluginSkip(EOFError):
    """跳过插件加载。"""


class PluginLoadError(Exception):
    """兼容层内部的通用插件加载错误。"""


class NotValidPluginError(AssertionError, PluginLoadError):
    """不是合法插件时引发。"""


class PluginCircularDependencyError(PluginLoadError):
    pass


class PluginNotFoundError(PluginLoadError):
    pass


class PluginAPINotFoundError(ModuleNotFoundError, PluginLoadError):
    """插件 API 未找到错误。"""

    api_name = ""

    def __init__(self, api_name):
        self.api_name = api_name
        ModuleNotFoundError.__init__(
            self, "未找到插件 API: %s" % (api_name,))


class PluginAPIVersionError(ModuleNotFoundError, PluginLoadError):
    """插件 API 版本错误。"""

    def __init__(self, name, m_ver, n_ver):
        # 与 ToolDelta 一致：self.name / self.m_ver / self.n_ver
        self.name = name
        self.m_ver = m_ver
        self.n_ver = n_ver
        ModuleNotFoundError.__init__(
            self,
            "插件 API %s 版本错误: 需要 %s，实际 %s" % (name, n_ver, m_ver))


__all__ = [
    "PluginSkip",
    "NotValidPluginError",
    "PluginCircularDependencyError",
    "PluginLoadError",
    "PluginNotFoundError",
    "PluginAPINotFoundError",
    "PluginAPIVersionError",
]
