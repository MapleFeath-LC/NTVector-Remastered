# -*- coding: utf-8 -*-
"""内置 ``pip`` 插件 API。

市场插件习惯 ``pip = self.GetPluginAPI("pip")`` 后再
``pip.require({"安装名": "导入名"})``。宿主没有安装 ``pip模块支持`` 插件时，
这里提供同签名的兜底实现，把库装进当前插件自己的 ``plugin_data`` 目录。
"""

from python_compat import deps


class PipAPI(object):
    """与市场 ``pip模块支持`` 插件保持一致的 API 形状。"""

    name = "pip模块安装支持"
    version = (0, 0, 8)

    def __init__(self):
        self.data_path = deps.current_target() or ""

    def install(self, packages, upgrade=False):
        """安装一批包（按 PyPI 发行名解释）。"""
        if isinstance(packages, str):
            packages = [packages]
        result = True
        for spec in list(packages or []):
            spec = str(spec or "").strip()
            if not spec:
                continue
            name, _, pinned = spec.partition("==")
            if upgrade:
                ok = deps.upgrade(name)
            else:
                ok = deps.ensure(name, pinned or None)
            if not ok:
                result = False
        return result

    def require(self, mapping):
        """``require({安装名: 导入名})``；缺失时才安装。"""
        return deps.require(mapping)

    def upgrade(self, *modules):
        result = True
        for name in modules:
            if not deps.upgrade(str(name or "")):
                result = False
        return result


def register():
    """把内置 pip API 挂到插件 API 表（真实 pip 插件加载后会覆盖）。"""
    from . import frame as frame_mod
    frame_mod._api_plugins.setdefault("pip", (PipAPI.version, PipAPI()))
    return frame_mod._api_plugins["pip"][1]
