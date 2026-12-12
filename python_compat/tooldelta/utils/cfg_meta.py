# -*- coding: utf-8 -*-
"""Schema 风格配置（对齐 ToolDelta ``utils.cfg_meta``）。

与 ``tooldelta.utils.cfg`` 的“模板 + 默认值”不同，这里用类型注解声明配置：

    class MyConfig(JsonSchema):
        display_name: str = field("显示名", "自动生成")
        timeout: int = field("超时秒数", 30)

    config = load_by_schema({...}, MyConfig)

注意 ``load_by_schema`` 的参数顺序是 **先数据、后类型**，与真实 ToolDelta
一致（市场插件 ``服服互通`` 就是按这个顺序调用的）。
"""

from pathlib import Path
from types import UnionType
from typing import Any, Generic, TypeVar, Union, get_args, get_origin

from ..constants import TOOLDELTA_PLUGIN_CFG_DIR
from ..config import _config_path
from .cfg import (
    PLUGINCFG_DEFAULT,
    PLUGINCFG_STANDARD_TYPE,
    _jsonfile_exists,
    get_cfg,
    write_default_cfg_file,
)

T = TypeVar("T")


def _is_union(typ):
    """``X | Y``（PEP 604）与 ``Optional[X]`` / ``Union[X, Y]``（typing 写法）。

    旧实现只认 ``isinstance(typ, UnionType)``，``typing.Optional`` 会落到
    末尾的 ``raise TypeError``，用 Optional 注解的插件首次加载即失败。
    """
    return isinstance(typ, UnionType) or get_origin(typ) in (Union, UnionType)


class _Missing(object):
    def __repr__(self):
        return "<missing>"


_missing = _Missing()


class ConfigError(Exception):
    """Schema 配置错误（按路径定位到具体键/索引）。"""

    def __init__(
        self,
        msg="",
        current_key_or_index="",
        fromerr=None,
    ):
        if msg:
            self.msg = msg
        elif fromerr is not None:
            self.msg = fromerr.msg
        else:
            self.msg = ""
        if current_key_or_index != "":
            if fromerr is not None:
                self.pos = [current_key_or_index, *fromerr.pos]
            else:
                self.pos = [current_key_or_index]
        else:
            self.pos = []

    def __str__(self):
        outputs = []
        for arg in self.pos:
            if isinstance(arg, str):
                outputs.append('键"%s"' % (arg,))
            elif isinstance(arg, int):
                outputs.append("列表第%d项" % (arg + 1,))
        return " 的 ".join(outputs) + ": " + self.msg


class _Field(Generic[T]):
    def __init__(self, field_name, default_value, optional=False):
        self.field_name = field_name
        self.default_value = default_value
        self.optional = optional
        self._annotation = None

    def __call__(self, annotation):
        self._annotation = annotation
        return self


def field(field_name, default=_missing, optional=False):
    """为 ``JsonSchema`` 子类标注配置字段。"""
    return _Field(field_name, default, optional)


class JsonSchema(object):
    """配置模板基类；子类用类型注解 + ``field()`` 声明字段。"""

    def __init__(self, **obj):
        for k, v in obj.items():
            if k not in self._fields:
                raise ValueError("设置默认配置时遇到未知字段 %s" % (k,))
            try:
                setattr(self, k, load_by_schema(v, self._fields[k]._annotation))
            except ConfigError as exc:
                raise ValueError("设置默认配置传参出错: " + exc.msg)
        for k, v in self._fields.items():
            if k not in obj:
                if v.default_value is _missing:
                    raise ValueError('字段 "%s" 缺失默认值' % (k,))
                setattr(self, k, v.default_value)

    def __init_subclass__(cls):
        cls._annotations = cls.__annotations__
        cls._fields = {}
        for k, v in cls.__dict__.items():
            annotation = cls._annotations.get(k)
            if annotation is not None and isinstance(v, _Field):
                cls._fields[k] = v(annotation)
        cls._checked = False


checkable_types = (str, int, float, bool, type(None))


def _get_cfg_type_name(typ):
    names = {
        str: "字符串",
        int: "整数",
        float: "浮点小数",
        bool: "true/false",
        type(None): "null",
        Any: "任意类型",
    }
    return names.get(typ, getattr(typ, "__name__", str(typ)))


def _annotation_type_check(typ):
    """校验类型注解是否在支持范围内。"""
    if typ in checkable_types or typ is Any:
        return
    if _is_union(typ):
        for t in get_args(typ):
            _annotation_type_check(t)
        return
    origin = get_origin(typ)
    if origin is not None:
        for t in get_args(typ):
            if t is not Ellipsis:
                _annotation_type_check(t)
        return
    if isinstance(typ, type) and issubclass(typ, JsonSchema):
        return
    raise TypeError("不支持的类型注释 %s" % (typ,))


def load_by_schema(obj, typ, field_name=""):
    """按类型注解 ``typ`` 校验并转换 ``obj``；失败抛 ``ConfigError``。"""
    if typ in checkable_types or typ is Any:
        if isinstance(obj, int) and typ is float:
            return obj
        if typ is Any:
            return obj
        if not isinstance(obj, typ):
            raise ConfigError(
                "值 %s 类型错误, 需为 %s, 得到 %s"
                % (obj, _get_cfg_type_name(typ), _get_cfg_type_name(type(obj))),
                field_name,
            )
        return obj
    if _is_union(typ):
        for t in get_args(typ):
            try:
                return load_by_schema(obj, t, field_name)
            except ConfigError:
                pass
        raise ConfigError(
            "值 %s 类型错误, 需为 %s, 得到 %s"
            % (obj, _get_cfg_type_name(typ), _get_cfg_type_name(type(obj))),
            field_name,
        )
    origin = get_origin(typ)
    if origin is not None:
        if origin is list:
            if not isinstance(obj, list):
                raise ConfigError(
                    "值 %s 类型错误, 需为列表, 得到 %s"
                    % (obj, _get_cfg_type_name(type(obj))),
                    field_name,
                )
            sub_type = get_args(typ)[0]
            lst = []
            for i, v in enumerate(obj):
                try:
                    lst.append(load_by_schema(v, sub_type))
                except ConfigError as exc:
                    raise ConfigError(current_key_or_index=i, fromerr=exc)
            return lst
        if origin is dict:
            if not isinstance(obj, dict):
                raise ConfigError(
                    "值 %s 类型错误, 需为json对象, 得到 %s"
                    % (obj, _get_cfg_type_name(type(obj))),
                    field_name,
                )
            # 单参写法 ``dict[str]``（等价于 dict[str, Any]）：旧实现直接取
            # get_args(typ)[1] → IndexError，把配置加载变成裸异常。
            args = get_args(typ)
            sub_type = args[1] if len(args) > 1 else Any
            dic = {}
            for k, v in obj.items():
                try:
                    dic[k] = load_by_schema(v, sub_type)
                except ConfigError as exc:
                    raise ConfigError(current_key_or_index=k, fromerr=exc)
            return dic
        if origin is tuple:
            if not isinstance(obj, list):
                raise ConfigError(
                    "值 %s 类型错误, 需为列表, 得到 %s"
                    % (obj, _get_cfg_type_name(type(obj))),
                    field_name,
                )
            sub_types = get_args(typ)
            if len(obj) != len(sub_types):
                raise ConfigError(
                    "值 %s 类型错误, 需为长度为 %d 的列表, 实际上为 %d"
                    % (obj, len(sub_types), len(obj)),
                    field_name,
                )
            lst = list(obj)
            for i, (sub_schema, item) in enumerate(zip(sub_types, lst)):
                try:
                    lst[i] = load_by_schema(item, sub_schema)
                except ConfigError as exc:
                    raise ConfigError(current_key_or_index=i, fromerr=exc)
            return lst
        raise RuntimeError("未知泛型类型 %s" % (typ,))
    if isinstance(typ, type) and issubclass(typ, JsonSchema):
        if not isinstance(obj, dict):
            raise ConfigError(
                "值 %s 类型错误, 需为json, 得到 %s"
                % (obj, _get_cfg_type_name(type(obj))),
                field_name,
            )
        instance = typ()
        for k, v in instance._fields.items():
            annotation = v._annotation
            sub_name = v.field_name
            if sub_name in obj:
                try:
                    setattr(instance, k, load_by_schema(obj[sub_name], annotation, sub_name))
                except ConfigError as exc:
                    raise ConfigError(current_key_or_index=sub_name, fromerr=exc)
            else:
                # 与真实 ToolDelta 的差别：只要字段声明了默认值就允许自动补全。
                # 1.3.7 的 ``not v.optional`` 判定会让大量市场插件在首次运行时
                # 直接报“缺少必填字段”，这里按插件的实际预期放宽。
                if v.default_value is _missing:
                    raise ConfigError("%s 缺少必填字段" % (v.field_name,))
                setattr(instance, k, v.default_value)
        return instance
    if typ is None:
        if obj is not None:
            raise ConfigError(
                "值 %s 类型错误, 需为null, 得到 %s"
                % (obj, _get_cfg_type_name(type(obj))))
        return obj
    raise ValueError("不支持的模版参数类型: %s" % (typ,))


# 旧版 ToolDelta 的名字，参数顺序同样是 (数据, 类型)
load_param_and_type_check = load_by_schema


def dump_param(obj):
    """把 ``JsonSchema`` 实例转回可写 JSON 的 dict。"""
    if isinstance(obj, JsonSchema):
        return {
            obj._fields[k].field_name: dump_param(v)
            for k, v in obj.__dict__.items()
            if not k.startswith("__")
        }
    if isinstance(obj, list):
        return [dump_param(v) for v in obj]
    if isinstance(obj, dict):
        return {k: dump_param(v) for k, v in obj.items()}
    if type(obj) in (str, int, float, bool, type(None)):
        return obj
    raise ValueError("Not support type to dump: %s" % (obj,))


def get_plugin_config_and_version(plugin_name, schema, default_vers):
    """读取/生成 schema 配置，返回 ``(配置对象, 版本元组)``。"""
    p = _config_path(plugin_name)
    if not _jsonfile_exists(p):
        obj = load_by_schema({}, schema)
        default_cfg = dict(PLUGINCFG_DEFAULT)
        default_cfg["配置项"] = dump_param(obj)
        default_cfg["配置版本"] = ".".join([str(n) for n in default_vers])
        write_default_cfg_file("%s.json" % (p,), default_cfg, force=True)
    cfg_get = get_cfg(p, PLUGINCFG_STANDARD_TYPE)
    cfg_vers = tuple(int(c) for c in str(cfg_get["配置版本"]).split("."))
    if len(cfg_vers) != 3:
        raise ValueError("配置文件出错：版本出错")
    return load_by_schema(cfg_get["配置项"], schema), cfg_vers
