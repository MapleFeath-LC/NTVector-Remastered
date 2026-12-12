# -*- coding: utf-8 -*-
"""启动器内部 API 的兼容占位。

这些能力依赖 ToolDelta NeoLib 的原生注入，Vector 无法等价提供。
保留同名类是为了让市场插件完成 import 与 isinstance 判断；真正调用
未实现的成员时会得到明确的 NotImplementedError，而不是 ImportError。
"""


class _Unsupported(object):
    def __getattr__(self, item):
        if item.startswith("__"):
            raise AttributeError(item)
        raise NotImplementedError(
            "Vector 兼容层未实现 launch_cli.%s（该能力依赖 ToolDelta NeoLib）" % item)


class FrameFateArk(_Unsupported):
    def __init__(self, *args, **kwargs):
        self.injected = False


class FrameNeOmgAccessPoint(_Unsupported):
    def __init__(self, *args, **kwargs):
        self.injected = False


class NeOmegaAccessPoint(FrameNeOmgAccessPoint):
    pass


__all__ = ["FrameFateArk", "FrameNeOmgAccessPoint", "NeOmegaAccessPoint"]
