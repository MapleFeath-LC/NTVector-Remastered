# -*- coding: utf-8 -*-
"""插件配置（对齐 ToolDelta ``tooldelta.utils.cfg``）。

市场插件按真实 ToolDelta 的语义使用本模块：

* ``CFG_STD = {"键": cfg.PInt, "列表": cfg.JsonList(str, 3)}`` 是“标准模板”；
* ``CFG_DEFAULT = {"键": 1, "列表": []}`` 是默认值；
* ``Plugin.get_config_and_version(template, default)`` 返回 ``(配置, 版本)``，
  配置文件结构是 ``{"配置版本": "x.y.z", "配置项": {...}}``；
* ``check_auto(template, value)`` 是**校验器**（不合法抛 ``ConfigError``），
  不是返回校验闭包的工厂；
* ``upgrade_plugin_config(name, configs, version)`` 直接用新内容覆盖写回。

因此本文件是按参考实现逐项移植的，只把配置目录换成兼容层外的常量，
并保留 ``auto_to_std(cfg, default=None)`` 的宽松签名（默认值参数被忽略）。
"""

import json
import os
import re
from pathlib import Path

from .constants import TOOLDELTA_PLUGIN_CFG_DIR

NoneType = type(None)
VERSION = tuple

PLUGINCFG_DEFAULT = {"配置版本": "0.0.1", "配置项": None}
PLUGINCFG_STANDARD_TYPE = {"配置版本": str, "配置项": (NoneType, dict)}


class ConfigError(Exception):
    """配置文件错误。"""

    def __init__(self, errStr, errPos=None):
        if errPos is None:
            errPos = []
        self.errPos = errPos
        self.args = (errStr,)


class ConfigKeyError(ConfigError):
    """配置 json 的键错误。"""


class ConfigValueError(ConfigError):
    """配置 json 的值错误。"""


class VersionLowError(ConfigError):
    """配置 json 的版本过低的错误。"""


class JsonList(object):
    """配置文件的列表类型：``JsonList(元素模板, 长度限制)``。"""

    def __init__(self, patt, len_limit=-1):
        self.patt = patt
        self.len_limit = len_limit


class AnyKeyValue(object):
    """配置文件的任意键名键值对类型。"""

    def __init__(self, val_type):
        self.type = val_type


class KeyGroup(object):
    """配置文件的键组，充当 dict_key 使用。"""

    def __init__(self, *keys):
        self.keys = keys


class PInt(int):
    """正整数标记类型。"""


class NNInt(int):
    """非负整数标记类型。"""


class PFloat(float):
    """正浮点标记类型。"""


class NNFloat(float):
    """非负浮点标记类型。"""


class IntRange(object):
    """整数范围标记类型。"""

    def __init__(self, min, max):
        self.min = min
        self.max = max


class FloatRange(object):
    """浮点范围标记类型。"""

    def __init__(self, min, max):
        self.min = min
        self.max = max


class PNumber(object):
    """正数标记类型。"""


class NNNumber(object):
    """非负数标记类型。"""


class FindNone(object):
    """找不到值（用作 ``dict.get`` 的哨兵）。"""


def _cfg_isinstance_single(obj, typ):
    if not isinstance(typ, type):
        raise TypeError(
            "_cfg_isinstance arg 1 must be a type, not %r" % (typ,))
    if typ is PInt:
        return isinstance(obj, int) and not isinstance(obj, bool) and obj > 0
    if typ is NNInt:
        return isinstance(obj, int) and not isinstance(obj, bool) and obj >= 0
    if typ is PFloat:
        return isinstance(obj, float) and obj > 0
    if typ is NNFloat:
        return (isinstance(obj, float) or obj == 0) and obj >= 0
    if typ is PNumber:
        return isinstance(obj, (int, float)) and not isinstance(obj, bool) and obj > 0
    if typ is NNNumber:
        return isinstance(obj, (int, float)) and not isinstance(obj, bool) and obj >= 0
    return isinstance(obj, typ)


def _cfg_isinstance(obj, typ):
    """专用类型检测：支持 ``PInt`` 等“值域类型”。"""
    if isinstance(typ, type):
        return _cfg_isinstance_single(obj, typ)
    if isinstance(typ, tuple):
        try:
            return any(_cfg_isinstance_single(obj, i) for i in typ)
        except TypeError as exc:
            raise ValueError(
                "_cfg_isinstance arg 2 can't be: %r" % (typ,)) from exc
    raise ValueError("_cfg_isinstance arg 2 can't be: %r" % (typ,))


def _get_cfg_type_name(typ):
    """把类型/值转换成中文类型名，用于报错信息。"""
    if not isinstance(typ, type):
        typ = type(typ)
    names = {
        PInt: "正整数",
        NNInt: "非负整数",
        PFloat: "正浮点小数",
        NNFloat: "非负浮点小数",
        PNumber: "正数",
        NNNumber: "非负数",
        str: "字符串",
        float: "浮点小数",
        int: "整数",
        dict: "json 对象",
        list: "列表",
        bool: "true/false",
        NoneType: "null",
    }
    return names.get(typ, getattr(typ, "__name__", str(typ)))


def _jsonfile_exists(path):
    p = path if str(path).endswith(".json") else "%s.json" % (path,)
    return Path(p).is_file()


def write_default_cfg_file(path, default, force=False):
    """写默认配置文件；``force`` 为真时覆盖已有文件。"""
    if not str(path).endswith(".json"):
        path = "%s.json" % (path,)
    parent = os.path.dirname(os.path.abspath(str(path)))
    if parent:
        try:
            os.makedirs(parent, exist_ok=True)
        except OSError:
            pass
    if force or not os.path.isfile(path):
        with open(path, "w", encoding="utf-8") as f:
            json.dump(default, f, indent=4, ensure_ascii=False)


default_cfg = write_default_cfg_file


def get_cfg(path, standard_type):
    """读取 json 配置并按 ``standard_type`` 校验。"""
    if not str(path).endswith(".json"):
        path = "%s.json" % (path,)
    with open(path, encoding="utf-8") as f:
        try:
            obj = json.load(f)
        except json.JSONDecodeError as exc:
            raise ConfigValueError(
                "JSON 配置文件格式不正确，请修正或直接删除", None) from exc
    check_dict(standard_type, obj)
    return obj


def _config_path(plugin_name):
    # 插件名可能来自插件代码/第三方数据，直接拼接可越出配置目录：
    # 绝对路径、盘符（``:``）与 ``..`` 段都会落到任意位置，因此只放行
    # “不含空段/. /.. 的相对名”（中文、空格等正常名称照常允许）。
    name = str(plugin_name)
    if not name or name in (".", "..") or os.path.isabs(name) or ":" in name:
        raise ValueError("invalid plugin config name: %r" % (name,))
    if any(seg in ("", ".", "..") for seg in re.split(r"[\\/]", name)):
        raise ValueError("invalid plugin config name: %r" % (name,))
    root = Path(TOOLDELTA_PLUGIN_CFG_DIR)
    try:
        root.mkdir(parents=True, exist_ok=True)
    except OSError:
        pass
    return root / name


def get_plugin_config_and_version(
    plugin_name, schema, default, default_vers, default_version=None
):
    """读取插件配置，返回 ``(配置项, 版本元组)``。

    兼容层内部旧调用可能把版本放在第 4 个位置；真实 ToolDelta 的签名就是
    4 个参数（``default_vers``），额外的 ``default_version`` 仅为向后兼容。
    """
    assert isinstance(schema, dict)
    vers = default_vers if default_vers is not None else default_version
    p = _config_path(plugin_name)
    if not _jsonfile_exists(p) and default:
        defaultCfg = dict(PLUGINCFG_DEFAULT)
        defaultCfg["配置项"] = default
        defaultCfg["配置版本"] = ".".join([str(n) for n in (vers or (0, 0, 1))])
        check_auto(schema, default)
        write_default_cfg_file("%s.json" % (p,), defaultCfg, force=True)
    cfg_stdtyp = dict(PLUGINCFG_STANDARD_TYPE)
    cfg_stdtyp["配置项"] = schema
    cfgGet = get_cfg(p, cfg_stdtyp)
    try:
        cfgVers = tuple(int(c) for c in str(cfgGet["配置版本"]).split("."))
    except (TypeError, ValueError) as exc:
        raise ConfigValueError("配置文件出错：版本出错", None) from exc
    if len(cfgVers) != 3:
        raise ValueError("配置文件出错：版本出错")
    return cfgGet["配置项"], cfgVers


def upgrade_plugin_config(plugin_name, configs, version):
    """用 ``configs`` 覆盖写回插件配置文件（版本同步更新）。"""
    p = _config_path(plugin_name)
    defaultCfg = dict(PLUGINCFG_DEFAULT)
    defaultCfg["配置项"] = configs
    defaultCfg["配置版本"] = ".".join([str(n) for n in version])
    write_default_cfg_file("%s.json" % (p,), defaultCfg, force=True)


def check_auto(standard, val, fromkey="?"):
    """校验 ``val`` 是否符合 ``standard``；不合法抛 ``ConfigError``。"""
    if fromkey is FindNone:
        raise ValueError("不允许传入 FindNone")
    if isinstance(standard, type):
        if not _cfg_isinstance(val, standard):
            if isinstance(val, dict):
                raise ConfigValueError(
                    'JSON 键"%s" 对应值的类型不正确：需要 %s, '
                    "实际上为 json 对象：%s"
                    % (fromkey, _get_cfg_type_name(standard),
                       json.dumps(val, ensure_ascii=False)))
            raise ConfigValueError(
                'JSON 键"%s" 对应值的类型不正确：需要 %s, 实际上为 %s'
                % (fromkey, _get_cfg_type_name(standard),
                   _get_cfg_type_name(val)))
    elif isinstance(standard, JsonList):
        check_list(standard, val, fromkey)
    elif isinstance(standard, (dict, AnyKeyValue)):
        check_dict(standard, val, fromkey)
    elif isinstance(standard, IntRange):
        check_auto(int, val, fromkey)
        if not standard.min <= val <= standard.max:
            raise ConfigValueError(
                'JSON 键"%s" 对应值的范围不正确：需要 %s ~ %s, 实际上为 %s'
                % (fromkey, standard.min, standard.max, val))
    elif isinstance(standard, FloatRange):
        check_auto(float, val, fromkey)
        if not standard.min <= val <= standard.max:
            raise ConfigValueError(
                'JSON 键"%s" 对应值的范围不正确：需要 %s ~ %s, 实际上为 %s'
                % (fromkey, standard.min, standard.max, val))
    elif isinstance(standard, (tuple, list)):
        errs = []
        for single_type in standard:
            try:
                check_auto(single_type, val, fromkey)
                break
            except Exception as err:
                errs.append(err)
        else:
            reason = "\n".join(str(err) for err in errs)
            raise ConfigValueError(
                'JSON 键 对应的键"%s" 类型不正确，以下为可能的原因：\n%s'
                % (fromkey, reason))
    else:
        raise ValueError(
            'JSON 键 "%s" 自动检测的标准类型传入异常：%r'
            % (fromkey, standard))


def auto_to_std(cfg, default=None):
    """从默认配置内容自动生成检测模板。

    注意：无法自动检测 ``AnyKeyValue`` / ``KeyGroup`` / ``PInt`` 等。
    ``default`` 参数仅为兼容旧调用保留，不参与生成。
    """
    if isinstance(cfg, dict):
        res = {}
        for k, v in cfg.items():
            if isinstance(v, (dict, list)):
                res[k] = auto_to_std(v)
            elif isinstance(v, (str, int, float, bool)):
                res[k] = type(v)
        return res
    if isinstance(cfg, list):
        setting_types = []
        for v in cfg:
            t = auto_to_std(v) if isinstance(v, (dict, list)) else type(v)
            if t not in setting_types:
                setting_types.append(t)
        if len(setting_types) == 1:
            return JsonList(setting_types[0])
        return JsonList(tuple(setting_types))
    raise ValueError("auto_to_std() 仅接受 dict 与 list 参数")


def check_dict(pattern, jsondict, from_key="?"):
    """按 ``pattern`` 校验字典；键/值不合规则抛 ``ConfigError``。"""
    if not isinstance(jsondict, dict):
        raise ValueError(
            'json 键"%s" 需要 json 对象，而不是 %s'
            % (from_key, _get_cfg_type_name(jsondict)))
    if isinstance(pattern, AnyKeyValue):
        for key, val in jsondict.items():
            check_auto(pattern.type, val, key)
        return
    for key, std_val in pattern.items():
        if isinstance(key, KeyGroup):
            for k, v in jsondict.items():
                if k in key.keys:
                    check_auto(std_val, v, k)
        elif isinstance(key, str):
            val_get = jsondict.get(key, FindNone)
            if val_get is FindNone:
                raise ConfigKeyError("不存在的 JSON 键：%s" % (key,))
            check_auto(std_val, val_get, key)
        else:
            raise ValueError(
                "Invalid key type: %s" % (key.__class__.__name__,))


def check_list(pattern, value, fromkey="?"):
    """按 ``JsonList`` 模板校验列表。"""
    if not isinstance(pattern, JsonList):
        raise ValueError("不是合法的标准列表检测样式")
    if not isinstance(value, list):
        raise ConfigValueError(
            'JSON 键 "%s" 需要列表 而不是 %s'
            % (fromkey, _get_cfg_type_name(value)))
    if pattern.len_limit != -1 and len(value) != pattern.len_limit:
        raise ConfigValueError(
            'JSON 键 "%s" 所对应的值列表有误：需要 %s 项，实际上为 %s 项'
            % (fromkey, pattern.len_limit, len(value)))
    for val in value:
        check_auto(pattern.patt, val, fromkey)


def only_digits(text):
    return bool(re.fullmatch(r"\d+", text))


def has_both_digit_and_letter(text):
    return bool(re.search(r"\d", text) and re.search(r"[a-zA-Z]", text))
