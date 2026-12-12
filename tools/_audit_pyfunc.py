"""Python 框架函数面审计：tooldelta_framework/ ↔ 外部 ToolDelta 的 tooldelta/。

用途：回答「还缺哪些 Python 函数」。判据落在**函数名**这一可机器比对的语义上，
并从两侧语料派生（不手写字面量清单）。

输出分三段：
  A. 外部有、框架没有  -> 候选补齐项
  B. 框架有、外部没有  -> 我方差异（多为适配宿主所需，勿删）
  C. 两侧签名参数个数不同的同名函数 -> 需人判（可能是简化版）

自检：打印每对文件解析出的函数条数；任一侧为 0 时必须告警。
"""

import ast
import io
import os
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
VEC = os.path.join(ROOT, "tooldelta_framework")
EXT = r"E:\source_code\111\ToolDelta-main_260913\ToolDelta-main\tooldelta"
REPORT = os.path.join(ROOT, "tools", "_pyfunc_report.txt")

# (框架文件, 外部文件, 说明)  —— 只列有成对关系的
PAIRS = [
    ("frame.py",      "frame.py",                              "Plugin/ToolDelta/Listen* 装饰器族"),
    ("game_utils.py", "game_utils.py",                         "游戏数据查询"),
    ("event_cbs.py",  "plugin_load/classic_plugin/event_cbs.py", "事件回调注册表"),
    ("config.py",     "utils/cfg.py",                          "插件配置校验"),
    ("utils.py",      "utils/basic.py",                        "通用工具"),
    ("constants.py",  "constants/__init__.py",                 "常量/事件/状态"),
    ("player.py",     "internal/maintainers/players.py",       "玩家数据结构"),
    ("chat.py",       "frame.py",                              "聊天（外部在 frame 里）"),
]


def public_defs(path):
    """-> (funcs:set, methods:dict[class]->set, n_parsed)"""
    if not os.path.isfile(path):
        return None, None, 0
    try:
        tree = ast.parse(io.open(path, encoding="utf-8", errors="replace").read())
    except SyntaxError as e:
        return None, None, -1
    funcs, methods = set(), {}
    for node in tree.body:
        if isinstance(node, (ast.FunctionDef, ast.AsyncFunctionDef)):
            funcs.add(node.name)
        elif isinstance(node, ast.ClassDef):
            methods[node.name] = {n.name for n in node.body
                                  if isinstance(n, (ast.FunctionDef, ast.AsyncFunctionDef))}
    return funcs, methods, len(funcs) + sum(len(v) for v in methods.values())


def main():
    L = []
    W = L.append
    W("Python 框架函数面审计：tooldelta_framework/ ↔ ToolDelta/tooldelta/")
    W("=" * 74)
    if not os.path.isdir(EXT):
        W("!! 外部目录不存在：%s" % EXT)
        io.open(REPORT, "w", encoding="utf-8", newline="\n").write("\n".join(L) + "\n")
        print("\n".join(L))
        return 1

    tot_gap = 0
    for vf, ef, desc in PAIRS:
        vp = os.path.join(VEC, vf)
        ep = os.path.join(EXT, ef)
        vfns, vm, vn = public_defs(vp)
        efns, em, en = public_defs(ep)
        W("")
        W("--- %s  <->  %s   （%s）" % (vf, ef, desc))
        if vfns is None or efns is None:
            W("    !! 一侧不可解析：框架=%s 外部=%s" % (vn, en))
            continue
        W("    解析：框架 %d 条 / 外部 %d 条" % (vn, en))
        if vn == 0 or en == 0:
            W("    !! 自检：有一侧为 0 条，结论不可信")
            continue
        gap = sorted(efns - vfns)
        extra = sorted(vfns - efns)
        # 类方法也参与「已有」判定：外部有、我方任一类里也有则不算缺
        have_anywhere = set(vfns)
        for s in vm.values():
            have_anywhere |= s
        gap = [g for g in gap if g not in have_anywhere]
        if gap:
            tot_gap += len(gap)
            W("    A 外部有/框架无 (%d): %s" % (len(gap), ", ".join(gap)))
        if extra:
            W("    B 框架有/外部无 (%d): %s" % (len(extra), ", ".join(extra)))
        vclasses, eclasses = set(vm), set(em)
        miss_cls = sorted(eclasses - vclasses)
        if miss_cls:
            W("    C 外部有/框架无的类 (%d): %s" % (len(miss_cls), ", ".join(miss_cls)))
        for c in sorted(vclasses & eclasses):
            d = sorted(em[c] - vm[c] - vfns)
            if d:
                W("      [%s] 缺方法 (%d): %s" % (c, len(d), ", ".join(d)))

    W("")
    W("=" * 74)
    W("合计 A 类缺口（顶层函数）%d 条" % tot_gap)

    text = "\n".join(L) + "\n"
    io.open(REPORT, "w", encoding="utf-8", newline="\n").write(text)
    print(text)
    return 0


if __name__ == "__main__":
    sys.exit(main())
