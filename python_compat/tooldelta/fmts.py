# -*- coding: utf-8 -*-
"""格式与日志输出（对齐 ToolDelta ``tooldelta.fmts``）。

市场插件实际调用名：``print_inf`` / ``print_err`` / ``print_war`` /
``print_suc`` / ``print_warn``。这里同时保留旧名 ``print_error`` 等，
避免 Vector 现有插件与市场插件任何一边失效。
"""

import re
import sys

from ._runtime import engine_module

# Bedrock 颜色代码：§ 后跟任意一个字符
_COLOR_CODE_RE = re.compile("§.")


# engine.message 的签名是 (sender, msg)：**单参调用必然抛 TypeError**。
# 旧实现每条日志都真调一次再吞掉异常，多插件高频打日志时每次都白造一个异常对象。
# 这里按「函数对象」缓存探测结论，语义保持不变：
#   * 真的接受单参（返回成功）→ 转发，与旧行为一致；
#   * 抛 TypeError（参数个数不符）→ 缓存「不接受」，后续直接走回退流；
#   * 抛其它异常（未进服 / 断线等瞬时错误）→ 本次仍回退，但**不否定**单参支持，
#     下次照常重试（与旧行为一致，避免把瞬时故障记成永久结论）。
_MESSAGE_PROBED_FN = None
_MESSAGE_TAKES_ONE_ARG = False


def _try_message_one_arg(eng, text):
    global _MESSAGE_PROBED_FN, _MESSAGE_TAKES_ONE_ARG
    message = getattr(eng, "message", None)
    if message is None:
        return False
    if message is not _MESSAGE_PROBED_FN:
        _MESSAGE_PROBED_FN = message
        try:
            message(text)
            _MESSAGE_TAKES_ONE_ARG = True
            return True
        except TypeError:
            _MESSAGE_TAKES_ONE_ARG = False
            return False
        except Exception:
            _MESSAGE_TAKES_ONE_ARG = True
            return False
    if not _MESSAGE_TAKES_ONE_ARG:
        return False
    try:
        message(text)
        return True
    except Exception:
        return False


class _Fmt(object):
    def __init__(self):
        self.prefix = "[Vector]"

    def _write(self, text, fallback_stream):
        eng = engine_module()
        if eng is not None and _try_message_one_arg(eng, text):
            return
        fallback_stream.write(text + "\n")
        fallback_stream.flush()

    def _emit(self, tag, msg, fallback_stream):
        self._write(tag + " " + str(msg), fallback_stream)

    def print_inf(self, msg):
        self._emit("[INFO]", msg, sys.stdout)

    def print_err(self, msg):
        self._emit("[ERROR]", msg, sys.stderr)

    def print_war(self, msg):
        self._emit("[WARN]", msg, sys.stderr)

    def print_suc(self, msg):
        self._emit("[OK]", msg, sys.stdout)

    def print_debug(self, msg):
        pass

    # 旧 Vector 框架使用的别名
    def print_error(self, msg):
        self.print_err(msg)

    def print_warning(self, msg):
        self.print_war(msg)

    def print_success(self, msg):
        self.print_suc(msg)

    def print_warn(self, msg):
        self.print_war(msg)

    # ---- 市场插件常用的显示辅助 ----
    def print(self, msg):
        self.print_inf(msg)

    def print_load(self, msg):
        self.print_inf(msg)

    def clean_print(self, msg):
        """原样输出（保留 § 颜色码），供聊天栏界面使用。"""
        self._write(str(msg), sys.stdout)

    def print_with_info(self, msg, info):
        self._write(str(info) + str(msg), sys.stdout)

    def clean_fmt(self, msg):
        """去掉 § 颜色码，用于写入日志文件。"""
        return _COLOR_CODE_RE.sub("", str(msg))

    def fmt_info(self, msg):
        return self.prefix + " " + str(msg)

    def colormode_replace(self, text, mode=7):
        """彩色彩色模式替换：宿主控制台已按 UTF-8 输出，原样返回。"""
        return str(text)

    def c_log(self, color, text):
        self.clean_print(text)


fmts = _Fmt()


# 模块级函数：允许 ``from tooldelta.fmts import print_inf``
def print_inf(msg):
    fmts.print_inf(msg)


def print_err(msg):
    fmts.print_err(msg)


def print_war(msg):
    fmts.print_war(msg)


def print_suc(msg):
    fmts.print_suc(msg)


def print_warn(msg):
    fmts.print_war(msg)


def print_debug(msg):
    fmts.print_debug(msg)


# 旧名
print_error = print_err
print_warning = print_war
print_success = print_suc
