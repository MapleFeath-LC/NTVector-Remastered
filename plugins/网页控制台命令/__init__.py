# -*- coding: utf-8 -*-
"""网页控制台命令。

在本地起一个轻量 HTTP 服务，用网页输入控制台命令：

* 命中其他插件注册的控制台命令时，直接调用其处理函数；
* 其余输入按游戏命令发送（自动补 ``/``，可用配置关闭）；
* 日志页签读取「日志转发到游戏」插件暴露的 log_feed API；
* 默认只监听 127.0.0.1，可选访问密钥（URL 加 ``?key=...``）。
"""

import html
import json
import os
import re
import secrets
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, urlparse

from tooldelta import Plugin, cfg, plugin_entry

_API_NAME = "log_feed"
_API_VERSION = (1, 0, 0)

_PAGE = r"""<!DOCTYPE html>
<html lang="zh-CN">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>__TITLE__</title>
<style>
  :root{
    --bg:#0d1117; --panel:#161b22; --line:#21262d; --text:#d7dee8;
    --muted:#8b949e; --accent:#4cc2ff; --ok:#3fb950; --warn:#d29922;
    --err:#f85149; --info:#58a6ff;
  }
  *{box-sizing:border-box}
  html,body{height:100%}
  body{
    margin:0; background:var(--bg); color:var(--text);
    font:14px/1.55 "Segoe UI","Microsoft YaHei",system-ui,sans-serif;
    display:flex; flex-direction:column; overflow:hidden;
  }
  header{
    display:flex; align-items:center; gap:12px; padding:10px 16px;
    background:var(--panel); border-bottom:1px solid var(--line);
  }
  .brand{font-weight:700; letter-spacing:.3px}
  .brand span{color:var(--accent)}
  .status{margin-left:auto; display:flex; align-items:center; gap:8px; color:var(--muted); font-size:12px}
  .dot{width:8px; height:8px; border-radius:50%; background:var(--muted); box-shadow:0 0 0 3px rgba(255,255,255,.03)}
  .dot.on{background:var(--ok); box-shadow:0 0 8px rgba(63,185,80,.7)}
  .dot.off{background:var(--err)}
  .meta{display:flex; gap:14px; padding:7px 16px; background:#11161d; border-bottom:1px solid var(--line); color:var(--muted); font-size:12px}
  .meta b{color:var(--text); font-weight:600}
  .toolbar{
    display:flex; align-items:center; gap:8px; padding:8px 16px;
    border-bottom:1px solid var(--line); flex-wrap:wrap;
  }
  .chip{
    display:inline-flex; align-items:center; gap:5px; font-size:12px;
    padding:3px 9px; border:1px solid var(--line); border-radius:999px;
    color:var(--muted); cursor:pointer; user-select:none; background:#0f141b;
  }
  .chip input{appearance:none; width:8px; height:8px; border-radius:50%; background:#30363d; margin:0}
  .chip input:checked{background:var(--accent)}
  .spacer{flex:1}
  button{
    font:inherit; color:var(--text); background:#21262d; border:1px solid #30363d;
    border-radius:6px; padding:6px 14px; cursor:pointer;
  }
  button:hover{border-color:var(--accent); color:#fff}
  button.ghost{background:transparent; color:var(--muted); padding:4px 10px; font-size:12px}
  #logView{
    flex:1; overflow-y:auto; padding:10px 16px 16px; font-family:Consolas,"Cascadia Mono",monospace;
    font-size:13px; scroll-behavior:smooth;
  }
  .line{display:grid; grid-template-columns:66px 62px 1fr; gap:10px; padding:1px 0; white-space:pre-wrap; word-break:break-word}
  .line .t{color:#484f58}
  .line .tag{font-size:11px; letter-spacing:.4px; color:var(--muted)}
  .line.lv-ERROR .tag{color:var(--err)} .line.lv-ERROR .msg{color:#ffb4ae}
  .line.lv-WARN .tag{color:var(--warn)} .line.lv-WARN .msg{color:#e3b341}
  .line.lv-INFO .tag{color:var(--info)}
  .line.lv-OK .tag{color:var(--ok)}
  .line.lv-PLAIN .msg{color:#aab4c0}
  .result{
    margin:0 16px 8px; padding:8px 12px; border-radius:6px; font-family:Consolas,monospace;
    font-size:12px; white-space:pre-wrap; word-break:break-word; border:1px solid var(--line);
    background:#0f141b; color:var(--muted); max-height:120px; overflow:auto;
  }
  .result.ok{border-color:rgba(63,185,80,.45); color:#9ee6a8}
  .result.err{border-color:rgba(248,81,73,.5); color:#ffb4ae}
  footer{
    display:flex; align-items:center; gap:10px; padding:10px 16px;
    background:var(--panel); border-top:1px solid var(--line);
  }
  .prompt{color:var(--accent); font-family:Consolas,monospace; font-weight:700}
  #cmdInput{
    flex:1; font:inherit; font-family:Consolas,monospace; color:var(--text);
    background:#0d1117; border:1px solid #30363d; border-radius:6px; padding:8px 12px; outline:none;
  }
  #cmdInput:focus{border-color:var(--accent); box-shadow:0 0 0 2px rgba(76,194,255,.15)}
  @media (max-width:640px){
    .line{grid-template-columns:52px 52px 1fr; gap:6px}
    .meta{display:none}
  }
</style>
</head>
<body>
<header>
  <div class="brand">Vector <span>Console</span></div>
  <div class="status">
    <span id="dot" class="dot"></span>
    <span id="statusText">连接中…</span>
  </div>
</header>
<div class="meta">
  <span>机器人：<b id="bot">-</b></span>
  <span>在线：<b id="players">-</b></span>
  <span>日志：<b id="logState">-</b></span>
</div>
<div class="toolbar">
  <label class="chip"><input type="checkbox" data-level="ERROR" checked>ERROR</label>
  <label class="chip"><input type="checkbox" data-level="WARN" checked>WARN</label>
  <label class="chip"><input type="checkbox" data-level="INFO" checked>INFO</label>
  <label class="chip"><input type="checkbox" data-level="OK" checked>OK</label>
  <label class="chip"><input type="checkbox" data-level="PLAIN" checked>普通</label>
  <span class="spacer"></span>
  <button id="clearBtn" class="ghost">清空</button>
</div>
<div id="logView"></div>
<div id="result" class="result" hidden></div>
<footer>
  <span class="prompt">$</span>
  <input id="cmdInput" autocomplete="off" spellcheck="false"
         placeholder="控制台命令，或游戏命令（可省略 /）；Enter 发送，↑↓ 翻历史">
  <button id="sendBtn">发送</button>
</footer>
<script>
(function(){
  var KEY = new URLSearchParams(location.search).get("key") || "";
  var logView = document.getElementById("logView");
  var cmdInput = document.getElementById("cmdInput");
  var resultBox = document.getElementById("result");
  var dot = document.getElementById("dot");
  var statusText = document.getElementById("statusText");
  var since = 0;
  var autoScroll = true;
  var levels = {ERROR:true, WARN:true, INFO:true, OK:true, PLAIN:true};
  var history = [];
  var histIndex = 0;

  function withKey(url){
    if(!KEY) return url;
    return url + (url.indexOf("?") >= 0 ? "&" : "?") + "key=" + encodeURIComponent(KEY);
  }
  function esc(s){
    return String(s).replace(/[&<>"']/g, function(c){
      return {"&":"&amp;","<":"&lt;",">":"&gt;",'"':"&quot;","'":"&#39;"}[c];
    });
  }
  function setStatus(ok, text){
    dot.className = "dot " + (ok ? "on" : "off");
    statusText.textContent = text;
  }
  function addLine(item){
    if(!levels[item.level]) return;
    var row = document.createElement("div");
    row.className = "line lv-" + esc(item.level);
    row.innerHTML = '<span class="t">' + esc(item.time) + '</span>'
      + '<span class="tag">' + esc(item.level) + '</span>'
      + '<span class="msg">' + esc(item.text) + '</span>';
    logView.appendChild(row);
    while(logView.childElementCount > 600) logView.removeChild(logView.firstChild);
    if(autoScroll) logView.scrollTop = logView.scrollHeight;
  }
  function pollLogs(){
    fetch(withKey("/api/logs?since=" + since), {cache:"no-store"}).then(function(r){
      if(r.status === 401){ setStatus(false, "密钥错误或缺失"); return null; }
      return r.json();
    }).then(function(data){
      if(!data || !data.ok) return;
      if(data.seq) since = data.seq;
      var lines = data.lines || [];
      for(var i = 0; i < lines.length; i++) addLine(lines[i]);
      document.getElementById("logState").textContent =
        data.available === false ? "未加载日志插件" : (data.seq + " 条");
      setStatus(true, "已连接");
    }).catch(function(){ setStatus(false, "连接失败"); });
  }
  function pollStatus(){
    fetch(withKey("/api/status"), {cache:"no-store"}).then(function(r){
      if(!r.ok) return null;
      return r.json();
    }).then(function(d){
      if(!d || !d.ok) return;
      document.getElementById("bot").textContent = d.bot || "(未进服)";
      document.getElementById("players").textContent = (d.players || []).length + " 人";
    }).catch(function(){});
  }
  function sendCommand(){
    var text = cmdInput.value.trim();
    if(!text) return;
    history.push(text);
    histIndex = history.length;
    cmdInput.value = "";
    resultBox.hidden = false;
    resultBox.className = "result";
    resultBox.textContent = "> " + text + "\n执行中…";
    fetch(withKey("/api/command"), {
      method:"POST",
      headers:{"Content-Type":"application/json", "X-Auth-Key":KEY},
      body:JSON.stringify({command:text})
    }).then(function(r){
      if(r.status === 401){ resultBox.className = "result err"; resultBox.textContent = "密钥错误或缺失"; return null; }
      return r.json();
    }).then(function(data){
      if(!data) return;
      if(data.ok){
        resultBox.className = "result ok";
        resultBox.textContent = "> " + text + "\n" + (data.output || "已发送");
      }else{
        resultBox.className = "result err";
        resultBox.textContent = "> " + text + "\n" + (data.error || "执行失败");
      }
    }).catch(function(err){
      resultBox.className = "result err";
      resultBox.textContent = "> " + text + "\n请求失败：" + err;
    });
  }

  document.getElementById("sendBtn").onclick = sendCommand;
  cmdInput.addEventListener("keydown", function(ev){
    if(ev.key === "Enter"){
      sendCommand();
    }else if(ev.key === "ArrowUp"){
      if(histIndex > 0){ histIndex--; cmdInput.value = history[histIndex]; }
      ev.preventDefault();
    }else if(ev.key === "ArrowDown"){
      if(histIndex < history.length - 1){ histIndex++; cmdInput.value = history[histIndex]; }
      else { histIndex = history.length; cmdInput.value = ""; }
      ev.preventDefault();
    }
  });
  logView.addEventListener("scroll", function(){
    autoScroll = (logView.scrollHeight - logView.scrollTop - logView.clientHeight) < 40;
  });
  document.getElementById("clearBtn").onclick = function(){ logView.innerHTML = ""; };
  var boxes = document.querySelectorAll("input[data-level]");
  for(var i = 0; i < boxes.length; i++){
    boxes[i].addEventListener("change", function(ev){
      levels[ev.target.getAttribute("data-level")] = ev.target.checked;
      logView.innerHTML = "";
      since = 0;
    });
  }

  setInterval(pollLogs, 1200);
  setInterval(pollStatus, 5000);
  pollLogs();
  pollStatus();
})();
</script>
</body>
</html>
"""


class _WebServer(ThreadingHTTPServer):
    daemon_threads = True
    allow_reuse_address = True


class WebConsolePlugin(Plugin):
    name = "网页控制台命令"
    author = "Vector"
    version = (1, 0, 0)
    description = "本地网页控制台：执行控制台命令 / 游戏命令并查看日志"

    def __init__(self, frame):
        super().__init__(frame)
        std_cfg = {
            "监听地址": str,
            "端口": int,
            "访问密钥": str,
            "允许执行游戏命令": bool,
            "命令响应超时(秒)": int,
            "日志每次最多返回": int,
            "页面标题": str,
        }
        default_cfg = {
            "监听地址": "127.0.0.1",
            "端口": 8765,
            # 空密钥 = 无鉴权：本机任意进程 / DNS rebinding 网页都能执行命令，
            # 所以运行期会把空值替换成随机令牌（见 __init__）。
            "访问密钥": "",
            # 默认不允许直接下发游戏命令：控制台命令已经够用，误配置/被劫持时
            # 不应该立刻具备「在服里执行任意 /命令」的能力。
            "允许执行游戏命令": False,
            "命令响应超时(秒)": 5,
            "日志每次最多返回": 200,
            "页面标题": "Vector 控制台",
        }
        self.cfg_data, _ = cfg.get_plugin_config_and_version(
            self.name, std_cfg, default_cfg, self.version
        )
        self.bind_host = str(self.cfg_data["监听地址"]).strip() or "127.0.0.1"
        self.port = max(1, min(65535, int(self.cfg_data["端口"])))
        self.access_key = str(self.cfg_data["访问密钥"]).strip()
        if not self.access_key:
            # 空密钥会让 _auth_ok 无条件放行。改为进程内随机令牌并打印到控制台，
            # 用户从日志里复制到浏览器 ?key=<令牌>（重启会换新令牌）。
            self.access_key = secrets.token_urlsafe(16)
            self.print_war(
                "访问密钥为空，已生成本次运行的随机密钥：%s"
                % self.access_key
            )
        self.allow_game_command = bool(self.cfg_data["允许执行游戏命令"])
        self.cmd_timeout = max(1, min(60, int(self.cfg_data["命令响应超时(秒)"])))
        self.max_log_lines = max(20, min(1000, int(self.cfg_data["日志每次最多返回"])))
        self.page_title = str(self.cfg_data["页面标题"]) or "Vector 控制台"

        self._stop = threading.Event()
        self._server = None
        self._stopped = False

        self._start_server()
        if self._server is not None:
            watch = threading.Thread(target=self._watchdog)
            watch.daemon = True
            watch.start()
        self.ListenFrameExit(self._on_frame_exit)

    # ---------------- 服务生命周期 ----------------
    def _start_server(self):
        handler = self._make_handler()
        try:
            self._server = _WebServer((self.bind_host, self.port), handler)
        except OSError as err:
            self.print_err(
                "网页控制台启动失败：%s:%s 无法监听（%s）"
                % (self.bind_host, self.port, err)
            )
            self._server = None
            return
        worker = threading.Thread(target=self._serve)
        worker.daemon = True
        worker.start()
        suffix = "?key=..." if self.access_key else ""
        self.print_inf(
            "网页控制台已启动: http://%s:%d/%s" % (self.bind_host, self.port, suffix)
        )
        if self.bind_host not in ("127.0.0.1", "localhost", "::1"):
            self.print_war("网页控制台监听在非本机地址，请确认已配置访问密钥")

    def _serve(self):
        try:
            self._server.serve_forever(poll_interval=0.2)
        except Exception:
            pass

    def _watchdog(self):
        # 宿主热重载不会回调插件：发现注册表里已不是自己就自行关服，
        # 释放端口给新实例。
        from tooldelta import frame as frame_mod
        while not self._stop.wait(1.0):
            if frame_mod.get_plugin(self.name) is not self:
                self._shutdown()
                return

    def _shutdown(self):
        if self._stopped:
            return
        self._stopped = True
        self._stop.set()
        server = self._server
        self._server = None
        if server is not None:
            try:
                server.shutdown()
            except Exception:
                pass
            try:
                server.server_close()
            except Exception:
                pass

    def _on_frame_exit(self, _event=None):
        self._shutdown()

    # ---------------- HTTP ----------------
    @staticmethod
    def _authority_hostname(authority):
        """从 ``Host: [::1]:8765`` / ``Host: 127.0.0.1:8765`` 里取主机名。"""
        a = (authority or "").strip().lower()
        if not a:
            return ""
        if a.startswith("["):
            end = a.find("]")
            return a[:end + 1] if end != -1 else a
        return a.rsplit(":", 1)[0] if ":" in a else a

    def _loopback_listen(self):
        return self.bind_host in ("127.0.0.1", "localhost", "::1")

    def _request_origin_ok(self, host_header, origin_header):
        """Host / Origin 校验。

        * 只监听回环地址时：Host 必须是回环主机名 —— 挡 DNS rebinding
          （攻击者域名解析到 127.0.0.1 后，浏览器会带着对方的 Host 头访问本服务）。
        * 用户显式监听在其它地址时：无法预知访问域名，改为要求 Origin 与 Host 同源，
          鉴权仍靠访问密钥。
        没有 Origin 的请求（curl / 脚本）按非浏览器请求放行，密钥照常校验。
        """
        host = self._authority_hostname(host_header)
        if not host:
            return False
        if self._loopback_listen() and host not in (
            "127.0.0.1", "localhost", "::1", "[::1]"
        ):
            return False
        origin = (origin_header or "").strip()
        if origin:
            try:
                o_host = (urlparse(origin).hostname or "").lower()
            except Exception:
                return False
            if not o_host or o_host != host.strip("[]"):
                return False
        return True

    def _make_handler(self):
        plugin = self

        class Handler(BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def log_message(self, fmt, *args):
                # 访问日志不进控制台，避免和插件日志混在一起。
                pass

            def _send(self, code, body, content_type):
                if isinstance(body, str):
                    body = body.encode("utf-8")
                try:
                    self.send_response(code)
                    self.send_header("Content-Type", content_type)
                    self.send_header("Content-Length", str(len(body)))
                    self.send_header("Cache-Control", "no-store")
                    self.end_headers()
                    self.wfile.write(body)
                except Exception:
                    pass

            def _json(self, code, obj):
                self._send(code, json.dumps(obj, ensure_ascii=False),
                           "application/json; charset=utf-8")

            def _auth_ok(self, query):
                if not plugin.access_key:
                    return True
                sent = ""
                values = query.get("key")
                if values:
                    sent = values[0]
                if not sent:
                    sent = self.headers.get("X-Auth-Key", "")
                return sent == plugin.access_key

            def do_GET(self):
                try:
                    if not plugin._request_origin_ok(
                        self.headers.get("Host"), self.headers.get("Origin")
                    ):
                        self._json(403, {"ok": False, "error": "拒绝请求：Host/Origin 校验失败"})
                        return
                    parsed = urlparse(self.path)
                    query = parse_qs(parsed.query)
                    if not self._auth_ok(query):
                        if parsed.path.startswith("/api/"):
                            self._json(401, {"ok": False, "error": "未授权：缺少或错误的密钥"})
                        else:
                            self._send(401, "未授权：请在 URL 后追加 ?key=<访问密钥>",
                                       "text/plain; charset=utf-8")
                        return
                    if parsed.path in ("/", "/index.html"):
                        page = _PAGE.replace("__TITLE__", html.escape(plugin.page_title))
                        self._send(200, page, "text/html; charset=utf-8")
                    elif parsed.path == "/api/logs":
                        self._json(200, plugin._logs_payload(query))
                    elif parsed.path == "/api/status":
                        self._json(200, plugin._status_payload())
                    else:
                        self._json(404, {"ok": False, "error": "not found"})
                except Exception as err:
                    self._json(500, {"ok": False, "error": str(err)})

            def do_POST(self):
                try:
                    if not plugin._request_origin_ok(
                        self.headers.get("Host"), self.headers.get("Origin")
                    ):
                        self._json(403, {"ok": False, "error": "拒绝请求：Host/Origin 校验失败"})
                        return
                    parsed = urlparse(self.path)
                    if parsed.path != "/api/command":
                        self._json(404, {"ok": False, "error": "not found"})
                        return
                    if not self._auth_ok(parse_qs(parsed.query)):
                        self._json(401, {"ok": False, "error": "未授权：缺少或错误的密钥"})
                        return
                    length = int(self.headers.get("Content-Length", "0") or 0)
                    if length <= 0 or length > 16384:
                        self._json(400, {"ok": False, "error": "请求体为空或过大"})
                        return
                    raw = self.rfile.read(length)
                    try:
                        data = json.loads(raw.decode("utf-8"))
                    except Exception:
                        self._json(400, {"ok": False, "error": "JSON 格式不正确"})
                        return
                    result = plugin._run_command(str(data.get("command", "")))
                    self._json(200, result)
                except Exception as err:
                    self._json(500, {"ok": False, "error": str(err)})

        return Handler

    # ---------------- 业务 ----------------
    def _log_api(self):
        try:
            return self.GetPluginAPI(_API_NAME, _API_VERSION, force=False)
        except Exception:
            return None

    def _logs_payload(self, query):
        api = self._log_api()
        if api is None:
            return {"ok": True, "available": False, "seq": 0, "lines": []}
        try:
            since = int((query.get("since") or ["0"])[0])
        except (TypeError, ValueError):
            since = 0
        if since <= 0:
            lines = api.buffered(self.max_log_lines)
        else:
            lines = api.snapshot_since(since)
            if len(lines) > self.max_log_lines:
                lines = lines[-self.max_log_lines:]
        return {
            "ok": True,
            "available": True,
            "seq": api.current_seq(),
            "lines": lines,
        }

    def _status_payload(self):
        bot = ""
        players = []
        try:
            bot = str(getattr(self.game_ctrl, "bot_name", "") or "")
        except Exception:
            bot = ""
        try:
            players = list(self.game_ctrl.allplayers or [])
        except Exception:
            players = []
        commands = []
        try:
            for item in self.frame.get_console_cmd_triggers():
                for trigger in item.get("triggers") or []:
                    commands.append(str(trigger))
        except Exception:
            commands = []
        return {
            "ok": True,
            "bot": bot,
            "in_game": bool(bot) or bool(players),
            "players": players,
            "console_commands": commands,
        }

    def _get_console_triggers(self):
        try:
            return list(self.frame.get_console_cmd_triggers() or [])
        except Exception:
            return []

    def _find_trigger(self, command):
        for item in self._get_console_triggers():
            for trigger in item.get("triggers") or []:
                if command == trigger or command.startswith(trigger + " "):
                    return item
        return None

    def _run_console(self, text):
        """执行控制台命令；交互式命令可能阻塞，所以限时等待。"""
        box = {}

        def worker():
            try:
                box["result"] = self.frame.process_console_input(text)
            except Exception as err:
                box["error"] = err

        task = threading.Thread(target=worker)
        task.daemon = True
        task.start()
        task.join(self.cmd_timeout)
        if task.is_alive():
            return "执行超时（命令可能仍在等待输入，输出见日志）"
        if "error" in box:
            return "执行出错：%s" % box["error"]
        value = box.get("result")
        return "" if value is None else str(value)

    def _format_output(self, resp):
        if resp is None:
            return "（%.0f 秒内没有收到命令响应）" % self.cmd_timeout
        lines = []
        success = getattr(resp, "SuccessCount", 0)
        for item in getattr(resp, "OutputMessages", []) or []:
            message = str(getattr(item, "Message", "") or "")
            params = getattr(item, "Parameters", []) or []
            if params:
                text = message + " " + " ".join([str(p) for p in params])
            else:
                text = message
            text = text.strip()
            if text:
                lines.append(text)
        lines.append("SuccessCount: %s" % success)
        return "\n".join(lines)

    def _run_command(self, text):
        text = str(text or "").strip()
        if not text:
            return {"ok": False, "error": "命令为空"}
        trigger_item = self._find_trigger(text)
        if trigger_item is not None:
            return {"ok": True, "kind": "console", "output": self._run_console(text)}
        if not self.allow_game_command:
            return {
                "ok": False,
                "error": "未注册的控制台命令；如需直接发送游戏命令，请开启配置项“允许执行游戏命令”",
            }
        command = text if text.startswith("/") else "/" + text
        try:
            resp = self.game_ctrl.sendcmd(command, True, self.cmd_timeout)
        except Exception as err:
            return {"ok": False, "error": "发送失败：%s" % err}
        return {
            "ok": True,
            "kind": "game",
            "command": command,
            "output": self._format_output(resp),
        }


entry = plugin_entry(WebConsolePlugin)
