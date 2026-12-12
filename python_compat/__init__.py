# -*- coding: utf-8 -*-
"""Vector 的 ToolDelta 经典插件兼容层。

用法（由 ``PythonRuntime`` 调用）::

    import python_compat
    python_compat.install()

安装后宿主 C 扩展 ``tooldelta`` 会同时具备 ToolDelta 语义：
``from tooldelta import Plugin, plugin_entry, Player, Chat, cfg, fmts, ...``。
"""

_installed = False


def install():
    """安装兼容层（幂等）。"""
    global _installed
    if _installed:
        return True
    from . import bootstrap
    _installed = bootstrap.install()
    return _installed


def is_installed():
    return _installed


def on_plugin_loading(name, plugin_root=""):
    from . import bootstrap
    return bootstrap.on_plugin_loading(name, plugin_root)


def on_plugin_loaded(name):
    from . import bootstrap
    return bootstrap.on_plugin_loaded(name)


def on_plugin_unloaded(name):
    from . import bootstrap
    return bootstrap.on_plugin_unloaded(name)


def on_all_plugins_loaded():
    from . import bootstrap
    return bootstrap.on_all_plugins_loaded()


def reset_all():
    from . import bootstrap
    return bootstrap.reset_all()
