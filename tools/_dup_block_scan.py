"""找出跨文件重复的连续代码块（归一化后 >= 8 行），用于人工判断可合并项。"""
import hashlib
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
if len(sys.argv) > 1:
    ROOT = os.path.join(ROOT, sys.argv[1])
EXCL = ("include", "third_party", "out", "x64", ".vs", "build", "_comment_backup")
MIN_LINES = 8


def norm(line):
    s = line.strip()
    if not s or s.startswith("//") or s.startswith("*") or s.startswith("/*"):
        return None
    s = re.sub(r"\s+", " ", s)
    return s


def blocks(path):
    try:
        raw = open(path, encoding="utf-8", errors="replace").read().splitlines()
    except OSError:
        return
    cur = []
    start = 0
    for i, line in enumerate(raw, 1):
        n = norm(line)
        if n is None:
            if len(cur) >= MIN_LINES:
                yield start, hashlib.sha1("\n".join(cur).encode()).hexdigest(), len(cur)
            cur = []
            continue
        if not cur:
            start = i
        cur.append(n)
    if len(cur) >= MIN_LINES:
        yield start, hashlib.sha1("\n".join(cur).encode()).hexdigest(), len(cur)


def main():
    hits = {}
    for dirpath, dirnames, filenames in os.walk(ROOT):
        dirnames[:] = [d for d in dirnames if d not in EXCL]
        for fn in filenames:
            if not fn.endswith((".cpp", ".h")) or fn.startswith("stb_"):
                continue
            p = os.path.join(dirpath, fn)
            rel = os.path.relpath(p, ROOT).replace("\\", "/")
            for start, h, n in blocks(p):
                hits.setdefault(h, []).append((rel, start, n))
    pairs = []
    for h, v in hits.items():
        if len(v) > 1:
            files = {x[0] for x in v}
            if len(files) > 1:
                pairs.append((v[0][2], v))
    pairs.sort(key=lambda t: -t[0])
    for n, v in pairs[:25]:
        print("---- %d lines x%d" % (n, len(v)))
        for rel, start, _ in v:
            print("   %s:%d" % (rel, start))


if __name__ == "__main__":
    main()
