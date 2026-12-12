# -*- coding: utf-8 -*-
"""从真身 rotormodule.c 机械抽取「参考实现」，供 rotor 等价性对照实验使用。

真身：application/Python/rotormodule.c（本工程以 #include 方式编译进执行体，
      是线上真正跑的那份 rotor）。
做法：**逐字符原样切片**，只补最小的 C 垫片（PyObject_HEAD / PyMem_Malloc /
      Py_CHARMASK / PyObject_New / Py_DECREF / PyErr_NoMemory / TRUE / FALSE），
      不改写任何算法语句 —— 参考实现必须与真身逐字节同源。

输出：tools/_rotor_ref.inc

用法：python tools/_gen_rotor_ref.py
"""
import os
import sys

_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
_SRC = os.path.join(_ROOT, "application", "Python", "rotormodule.c")

if not os.path.exists(_SRC):
    print("reference not found: " + _SRC)
    sys.exit(2)

with open(_SRC, "r", encoding="utf-8", errors="replace") as f:
    text = f.read()

STRUCT_BEGIN = "typedef struct {"
STRUCT_END = "} Rotorobj;"
ALGO_BEGIN = "/* This defines the necessary routines to manage rotor objects */"
ALGO_END = "/* Rotor methods */"

i0 = text.find(STRUCT_BEGIN)
i1 = text.find(STRUCT_END, i0)
if i0 < 0 or i1 < 0:
    print("struct block not found")
    sys.exit(3)
struct_block = text[i0:i1 + len(STRUCT_END)]

j0 = text.find(ALGO_BEGIN)
j1 = text.find(ALGO_END, j0)
if j0 < 0 or j1 < 0:
    print("algorithm block markers not found")
    sys.exit(4)
algo_block = text[j0:j1]

# 参考实现必须真的把算法抽全（防止锚点漂移后抽出个空壳还「全过」）
for must in ("static double\nr_random", "set_key(", "rotorobj_new(", "RTR_init(",
             "RTR_advance(", "RTR_e_char(", "RTR_d_char(", "RTR_permute_rotor(",
             "RTR_d_region(", "RTR_e_region("):
    if must not in algo_block:
        print("sanity: missing in extracted block: %r" % must)
        sys.exit(5)

SHIMS = """// ---- 由 tools/_gen_rotor_ref.py 从 application/Python/rotormodule.c 抽取 ----
// 下面是真身算法段的**逐字切片**（只加最小垫片，未改写任何语句）。
#include <stdlib.h>
#include <string.h>

#define PyObject_HEAD
#define Py_CHARMASK(c) ((unsigned char)((c) & 0xff))
#define PyMem_Malloc malloc
#define PyMem_Free free
#define PyObject_New(type, tp) ((type*)calloc(1, sizeof(type)))
#define Py_DECREF(p) ((void)(p))
static void* PyErr_NoMemory(void) { return NULL; }

#ifndef TRUE
#define TRUE 1
#endif
#ifndef FALSE
#define FALSE 0
#endif
"""

print(SHIMS)
print(struct_block)
print("")
print(algo_block)
