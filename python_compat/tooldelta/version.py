# -*- coding: utf-8 -*-
"""版本信息（对齐参考实现 ``tooldelta/version.py``）。

插件只用 ``get_tool_delta_version()`` / ``check_tooldelta_version()`` 做最低版本
判定；宿主提供的兼容层等价于 ToolDelta 1.3.x 的接口面，因此这里报 1.3.8。
"""

_BASE = (1, 3, 8)


class SystemVersionException(SystemError):
    """系统版本不满足插件要求。"""


def get_tool_delta_version():
    """当前兼容层对应的 ToolDelta 版本号：(major, minor, patch)。"""
    return _BASE


def version_str(ver):
    return ".".join(str(x) for x in ver)


def check_tooldelta_version(need_vers):
    """插件声明的版本高于兼容层版本时抛 SystemVersionException。"""
    if tuple(need_vers) > get_tool_delta_version():
        raise SystemVersionException(
            "ToolDelta 版本不匹配, 需要最低 %s 版本, 当前 %s"
            % (version_str(need_vers), version_str(get_tool_delta_version()))
        )
