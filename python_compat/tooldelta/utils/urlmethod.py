# -*- coding: utf-8 -*-
"""网络下载工具（对齐 ToolDelta ``utils.urlmethod`` 常用函数）。"""

import hashlib
import os
import re
import socket
import urllib.request
from urllib.parse import urlparse

_global_github_src = "https://github.com"

# 单次下载的内存/磁盘上限。`resp.read()` 会把整个响应体一次性读进内存，
# 服务端（或中间人）随便返回一个超大文件就能把进程内存打满；这里分块读并在
# 超过上限时中止。
_MAX_DOWNLOAD_BYTES = 512 * 1024 * 1024
_CHUNK = 1 << 20


def _check_url(url):
    """只允许 http/https：urllib 还认 file:/ftp:/data: 等，
    被第三方数据污染时会变成任意本地文件读取入口。"""
    scheme = urlparse(url).scheme.lower()
    if scheme not in ("http", "https"):
        raise ValueError(f"unsupported url scheme: {scheme!r}")


def set_global_github_src_url(url):
    global _global_github_src
    _global_github_src = url


def get_global_github_src_url():
    return _global_github_src


def get_fastest_github_mirror():
    return _global_github_src


def githubdownloadurl_to_rawurl(url):
    return url.replace(
        "https://github.com/", "https://raw.githubusercontent.com/"
    ).replace("/blob/", "/")


def is_common_text_file(url_path):
    return bool(re.search(
        r"\.(txt|json|md|yml|yaml|py|js|ts|css|html|xml|csv)$", url_path, re.I))


def pretty_kb(n):
    try:
        n = float(n)
    except (TypeError, ValueError):
        return str(n)
    if n < 1024:
        return "%.1f B" % n
    if n < 1024 * 1024:
        return "%.1f KB" % (n / 1024.0)
    return "%.1f MB" % (n / 1024.0 / 1024.0)


def get_file_size(url):
    try:
        # file:// 等本地协议被拒绝（抛 ValueError），由下面的 except 返回 None。
        _check_url(url)
        req = urllib.request.Request(url, method="HEAD")
        with urllib.request.urlopen(req, timeout=10) as resp:
            length = resp.headers.get("Content-Length")
            return int(length) if length else None
    except Exception:
        return None


def _download_single(url, save_path, sha256=None):
    _check_url(url)
    req = urllib.request.Request(
        url, headers={"User-Agent": "Vector/1.0 (ToolDelta compat)"})
    with urllib.request.urlopen(req, timeout=30) as resp:
        chunks = []
        total = 0
        while True:
            chunk = resp.read(_CHUNK)
            if not chunk:
                break
            total += len(chunk)
            if total > _MAX_DOWNLOAD_BYTES:
                raise ValueError(
                    f"download exceeds {_MAX_DOWNLOAD_BYTES} bytes: {url}"
                )
            chunks.append(chunk)
        data = b"".join(chunks)
    if sha256 is not None:
        # 调用方给了摘要就必须校验：不匹配时**不落盘**，避免把投毒内容写进插件目录。
        digest = hashlib.sha256(data).hexdigest()
        if digest.lower() != str(sha256).lower():
            raise ValueError(f"sha256 mismatch for {url}")
    directory = os.path.dirname(os.path.abspath(save_path))
    if directory and not os.path.isdir(directory):
        os.makedirs(directory, exist_ok=True)
    with open(save_path, "wb") as f:
        f.write(data)
    return len(data)


def download_file_singlethreaded(url, save_dir, sha256=None):
    name = os.path.basename(url.split("?")[0]) or "download"
    return _download_single(url, os.path.join(save_dir, name), sha256)


def download_unknown_file(url, save_dir, sha256=None):
    return download_file_singlethreaded(url, save_dir, sha256)


def download_file_urls(urls, path, sha256=None):
    """依次尝试 urls，成功下载到 path。

    ``sha256`` 可选：给了就对下载内容做摘要校验，不匹配则视为该地址失败并
    尝试下一个（全部失败时抛最后一次的异常）。
    """
    if isinstance(urls, str):
        urls = [urls]
    last_err = None
    for url in urls:
        try:
            return _download_single(url, path, sha256)
        except Exception as err:
            last_err = err
    if last_err is not None:
        raise last_err
    raise ValueError("没有可用的下载地址")


def test_site_latency(urls, timeout=3.0):
    import time
    result = []
    for url in urls:
        start = time.time()
        try:
            # file:// 等本地协议被拒绝：不发起请求，直接记作不可达。
            _check_url(url)
            req = urllib.request.Request(url, method="HEAD")
            urllib.request.urlopen(req, timeout=timeout).close()
            result.append((url, time.time() - start))
        except Exception:
            result.append((url, float("inf")))
    return result


def measure_latencyt(url, timeout=3.0):
    return test_site_latency((url,), timeout)[0][1]


def reserve_free_port(start=2000, end=65535):
    """占用一个空闲端口并返回 ``(port, socket)``。

    这是 ``get_free_port`` 的无竞态版本：端口在返回后仍被 socket 持有，
    不会在「探测通过 → close → 调用方 bind」的窗口里被别的进程抢走。
    调用方拿到端口后必须自行 ``socket.close()`` 释放（或直接把 socket 交给
    监听逻辑）。
    """
    for port in range(start, min(end, 65536)):
        s = socket.socket()
        try:
            s.bind(("", port))
        except OSError:
            s.close()
            continue
        return port, s
    return None, None


def get_free_port(start=2000, end=65535):
    # 兼容旧接口：仍返回 int，但**存在探测与真正 bind 之间的竞态**
    #（本机其它进程可能在这段时间占用该端口）。需要严格保证时用 reserve_free_port。
    port, s = reserve_free_port(start, end)
    if s is not None:
        s.close()
    return port


def check_update():
    return None
