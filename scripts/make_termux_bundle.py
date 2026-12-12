#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
make_termux_bundle.py —— 从 Windows 部署目录（如 D:\\VQ）生成 Termux 可用的部署集。

背景
----
Windows 部署包（D:\\VQ）里有大量 Termux 用不上、甚至**有毒**的东西：

  Program.exe       Windows PE，Termux 上 Exec format error
  python312/        Windows 版 CPython stdlib（.pyd/.dll + 无 .so 的 lib/），
                    一旦被 PYTHONHOME 指到就 Fatal Python error: Failed to import encodings
  python312.dll     同上
  python3.dll       同上
  runtime/dotnet.exe  Windows .NET 运行时
  Vector_Launcher.zip  97 MB 的 Windows 打包
  start.py / *.bat   Windows 启动器

这个脚本只挑出**真正需要**的那部分，复制到一个干净的目录，并可选生成 tar.gz，
便于推到手机。Android 侧的 Program 必须用 build-termux.sh 在 Termux 里编译，
本脚本不会、也无法生成它 —— 它只在结果目录里留一个占位说明。

用法
----
  # 只生成目录（不含 Program，稍后自己放进 Termux 编出来的那个）
  python make_termux_bundle.py --src D:\\VQ --dst /tmp/vq_android

  # 生成目录 + tar.gz
  python make_termux_bundle.py --src D:\\VQ --dst ./vq_android --tar

  # 顺便把已编译好的 ELF Program 一起放进去
  python make_termux_bundle.py --src D:\\VQ --dst ./vq_android --program /path/to/Program --tar
"""

import argparse
import os
import shutil
import sys
import tarfile
import time

# ---- 必须带的：Program 运行期会按相对路径找它们（cwd 必须是这个目录）----
MUST_FILES = [
    "Config.ini",           # 协议号/引擎版本
    "config.json",          # 皮肤路径、ScriptMcp 开关
    "client_cfg.json",      # 用脚本还是 MCP
    "message.json",         # gen_uuid() 读 seed
    "steve.png",            # 默认皮肤
    "skin_data.json",
    "model.json",           # 皮肤模型
    "whitelist.txt",
    "vanilla.mcp",          # MCPK 归档；no_launch_mcp=1 时 load 失败会静默降级
]

# ---- 登录凭据：**默认不打包** ----
# auth_template.json / sauth.json 里是账号登录凭据。它们进 tar.gz 就等于把
# 账号随分发包一起发出去；确实要在自己的设备间搬运时才用
# --include-credentials 显式开启。
SENSITIVE_FILES = [
    "auth_template.json",   # 登录必需（但含凭据）
    "sauth.json",           # 登录必需（但含凭据）
]

# ---- 必须带的目录 ----
MUST_DIRS = [
    "source",               # init.py / redirect.py / proton.py —— Program 会 append './source'
    "scripts",              # 插件目录
]

# ---- 可选（有就带上）----
OPT_DIRS = [
    "nbs", "songs", "bridge", "groupBridge", "Vector_import", "files",
]

# ---- 明确排除：Windows 专属 或 Termux 上有毒 ----
EXCLUDE_NAMES = {
    "Program.exe",
    "python312", "python312.dll", "python3.dll",
    "runtime",
    "start.py", "start_termux.py",   # 启动器单独分发
    "__pycache__", ".vs", "x64",
}
EXCLUDE_SUFFIX = (".pyc", ".pdb", ".aps", ".obj", ".lib", ".exp")
EXCLUDE_PREFIX = ("Vector_Launcher", "START_LAUNCHER", "GET_AUTH")


def human(n):
    for u in ("B", "KB", "MB", "GB"):
        if n < 1024:
            return "%.1f %s" % (n, u)
        n /= 1024.0
    return "%.1f TB" % n


def should_exclude(name):
    if name in EXCLUDE_NAMES:
        return True
    if name.startswith(EXCLUDE_PREFIX):
        return True
    if name.lower().endswith(EXCLUDE_SUFFIX):
        return True
    return False


def copy_tree(src, dst, log):
    """复制一个目录，跳过排除项，返回 (文件数, 字节数)。"""
    n = 0
    total = 0
    for root, dirs, files in os.walk(src):
        dirs[:] = [d for d in dirs if not should_exclude(d)]
        rel = os.path.relpath(root, src)
        target_root = dst if rel == "." else os.path.join(dst, rel)
        os.makedirs(target_root, exist_ok=True)
        for f in files:
            if should_exclude(f):
                continue
            s = os.path.join(root, f)
            d = os.path.join(target_root, f)
            try:
                shutil.copy2(s, d)
                n += 1
                total += os.path.getsize(d)
            except OSError as e:
                log("  跳过 %s (%s)" % (s, e))
    return n, total


def assert_safe_target(src, dst):
    """``--force`` 会对 dst 做 ``shutil.rmtree``：先挡掉「删了就不可恢复」的目标。

    用户传的是绝对路径，误敲成盘根、家目录或源目录的上级时，rmtree 不会给任何
    二次确认的机会。
    """
    src_n = os.path.normcase(os.path.abspath(src))
    dst_n = os.path.normcase(os.path.abspath(dst)).rstrip("\\/")
    if not dst_n or os.path.dirname(dst_n) == "":
        raise ValueError("拒绝把盘符根/根目录作为输出目录: %s" % dst)
    if dst_n == src_n:
        raise ValueError("输出目录不能与源目录相同")
    if dst_n.startswith(src_n + os.sep) or src_n.startswith(dst_n + os.sep):
        raise ValueError("输出目录不能是源目录的子目录或上级目录: %s" % dst)
    protected = [
        os.environ.get("SystemRoot", ""),
        os.environ.get("ProgramFiles", ""),
        os.environ.get("ProgramFiles(x86)", ""),
        os.path.expanduser("~"),
    ]
    for p in protected:
        if not p:
            continue
        pn = os.path.normcase(os.path.abspath(p)).rstrip("\\/")
        if pn and (dst_n == pn or pn.startswith(dst_n + os.sep)
                   or dst_n.startswith(pn + os.sep)):
            raise ValueError("拒绝删除系统目录/家目录或其上下级: %s" % dst)


def main():
    ap = argparse.ArgumentParser(description="生成 Termux 可用的 Vector 部署集")
    ap.add_argument("--src", required=True, help="源目录，例如 D:\\VQ")
    ap.add_argument("--dst", required=True, help="输出目录")
    ap.add_argument("--program", help="已在 Termux 编译好的 ELF Program（可选）")
    ap.add_argument("--tar", action="store_true", help="额外生成 tar.gz")
    ap.add_argument("--force", action="store_true", help="目标已存在时覆盖")
    ap.add_argument("--include-credentials", action="store_true",
                    help="把 auth_template.json / sauth.json 一并打包（含账号凭据）")
    args = ap.parse_args()

    src = os.path.abspath(args.src)
    dst = os.path.abspath(args.dst)

    if not os.path.isdir(src):
        print("[错误] 源目录不存在: %s" % src)
        return 1
    try:
        assert_safe_target(src, dst)
    except ValueError as e:
        print("[错误] %s" % e)
        return 1
    if os.path.exists(dst):
        if not args.force:
            print("[错误] 目标已存在: %s（加 --force 覆盖）" % dst)
            return 1
        shutil.rmtree(dst)
    os.makedirs(dst)

    def log(m):
        print(m)

    print("=" * 60)
    print("源  : %s" % src)
    print("目标: %s" % dst)
    print("=" * 60)

    files_n = 0
    total = 0

    # 1) 必需文件
    print("\n[1] 必需文件")
    for name in MUST_FILES:
        s = os.path.join(src, name)
        if os.path.isfile(s):
            shutil.copy2(s, os.path.join(dst, name))
            sz = os.path.getsize(s)
            files_n += 1
            total += sz
            print("  ✓ %-22s %s" % (name, human(sz)))
        else:
            print("  ✗ %-22s 缺失（Android 上可能启不来）" % name)

    # 1b) 登录凭据（默认跳过）
    for name in SENSITIVE_FILES:
        s = os.path.join(src, name)
        if not os.path.isfile(s):
            continue
        if not args.include_credentials:
            print("  - %-22s 跳过（含登录凭据，需 --include-credentials）" % name)
            continue
        shutil.copy2(s, os.path.join(dst, name))
        sz = os.path.getsize(s)
        files_n += 1
        total += sz
        print("  ! %-22s %s（含登录凭据，勿分发）" % (name, human(sz)))

    # 2) 必需目录
    print("\n[2] 必需目录")
    for name in MUST_DIRS:
        s = os.path.join(src, name)
        if os.path.isdir(s):
            n, sz = copy_tree(s, os.path.join(dst, name), log)
            files_n += n
            total += sz
            print("  ✓ %-22s %d 文件, %s" % (name, n, human(sz)))
        else:
            print("  ✗ %-22s 缺失" % name)

    # 3) 可选目录
    print("\n[3] 可选目录")
    for name in OPT_DIRS:
        s = os.path.join(src, name)
        if os.path.isdir(s):
            n, sz = copy_tree(s, os.path.join(dst, name), log)
            files_n += n
            total += sz
            print("  ✓ %-22s %d 文件, %s" % (name, n, human(sz)))

    # 4) Program
    print("\n[4] Program")
    if args.program:
        p = os.path.abspath(args.program)
        if not os.path.isfile(p):
            print("  ✗ 指定路径不存在: %s" % p)
        else:
            with open(p, "rb") as f:
                magic = f.read(4)
            if magic != b"\x7fELF":
                print("  ✗ %s 不是 ELF（魔数 %s）" % (p, magic.hex()))
                print("      Termux 需要 ELF。请在 Termux 里用 build-termux.sh 编译，")
                print("      或确认你给的是 Android 版而非 Windows 版。")
            else:
                d = os.path.join(dst, "Program")
                shutil.copy2(p, d)
                os.chmod(d, 0o755)
                sz = os.path.getsize(d)
                files_n += 1
                total += sz
                print("  ✓ Program (ELF) %s" % human(sz))
    else:
        print("  ⚠ 未提供 --program")
        print("    请在 Termux 里执行: ./build-termux.sh")
        print("    然后把 build/application/Program 放到本目录（chmod +x）")

    # 5) 排除项清点
    print("\n[5] 已排除（Windows 专属 / Termux 上有毒）")
    for name in sorted(EXCLUDE_NAMES):
        if os.path.exists(os.path.join(src, name)):
            print("  - %s" % name)

    # 6) tar
    if args.tar:
        tar_path = dst.rstrip("/\\") + ".tar.gz"
        print("\n[6] 打包")
        with tarfile.open(tar_path, "w:gz") as tf:
            tf.add(dst, arcname=os.path.basename(dst.rstrip("/\\")))
        print("  ✓ %s (%s)" % (tar_path, human(os.path.getsize(tar_path))))

    print("\n" + "=" * 60)
    print("完成: %d 文件, %s" % (files_n, human(total)))
    print("=" * 60)
    print("\n推到手机:")
    print("  termux-setup-storage")
    print("  cp %s ~/ -r && cd ~/%s && chmod +x Program"
          % (os.path.basename(dst), os.path.basename(dst)))
    print("  python start_termux.py")
    return 0


if __name__ == "__main__":
    sys.exit(main())
