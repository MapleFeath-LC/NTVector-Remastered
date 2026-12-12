# -*- coding: utf-8 -*-
"""游戏内控制台命令。

把各插件通过 ``frame.add_console_cmd_trigger`` 注册的控制台命令，
以 ``.con`` 前缀开放到游戏内聊天栏，并按玩家名白名单限制使用者。

交互式命令（例如封禁系统的 ban / unban / offban）执行时：
- 把 ``input()`` 的提示私聊给玩家，并等待该玩家的下一条聊天作为输入；
- 把该线程里 ``fmts`` 的输出同步私聊给玩家。
"""

import builtins
import threading

from tooldelta import Plugin, cfg, fmts, game_utils, plugin_entry


class InGameConsolePlugin(Plugin):
    name = "游戏内控制台命令"
    author = "Vector"
    version = (1, 0, 0)
    description = "把控制台命令以 .con 前缀开放到游戏内，按玩家名白名单限制"

    def __init__(self, frame):
        super().__init__(frame)
        std_cfg = {
            "命令前缀": str,
            "允许使用的玩家名": cfg.JsonList(str),
            "交互等待超时(秒)": int,
            "是否转发命令输出到玩家": bool,
        }
        default_cfg = {
            "命令前缀": ".con",
            "允许使用的玩家名": [],
            "交互等待超时(秒)": 30,
            "是否转发命令输出到玩家": True,
        }
        self.cfg_data, _ = cfg.get_plugin_config_and_version(
            self.name, std_cfg, default_cfg, self.version
        )
        self.prefix = str(self.cfg_data["命令前缀"]).strip() or ".con"
        self.allowed_players = []
        for item in self.cfg_data["允许使用的玩家名"]:
            text = str(item).strip()
            if text:
                self.allowed_players.append(text.lower())
        self.input_timeout = max(1, int(self.cfg_data["交互等待超时(秒)"]))
        self.forward_output = bool(self.cfg_data["是否转发命令输出到玩家"])

        self._session_lock = threading.Lock()
        self._session_thread_id = None

        if not self.allowed_players:
            self.print_war("允许使用的玩家名 为空, 所有玩家都无法使用 %s 命令" % self.prefix)

        self.ListenChat(self.on_chat)

    # ---------------- 聊天入口 ----------------
    def on_chat(self, chat):
        player = getattr(chat, "player", None)
        name = str(getattr(player, "name", "") or "").strip().lower()
        if not name or name not in self.allowed_players:
            return
        command = self._extract_command(str(getattr(chat, "msg", "") or ""))
        if command is None:
            return
        command = command.strip()
        if command == "":
            self._show_help(player)
            return
        if command.lower() in ("help", "帮助", "?"):
            self._show_help(player)
            return
        if command.lower() in ("diag", "诊断"):
            self._show_diag(player)
            return
        trigger_item = self._find_trigger(command)
        if trigger_item is None:
            self._safe_show(player, "§c未知控制台命令: §f" + command)
            self._show_help(player)
            return
        if not self._session_lock.acquire(False):
            self._safe_show(
                player,
                "§c上一条 %s 命令还在等待输入, 请先完成或等待超时" % self.prefix,
            )
            return
        worker = threading.Thread(
            target=self._run_session, args=(player, trigger_item, command)
        )
        worker.daemon = True
        worker.start()

    def _extract_command(self, msg):
        """匹配前缀并返回后续命令文本; 不匹配返回 None。"""
        prefix = self.prefix
        if len(msg) < len(prefix):
            return None
        if msg[: len(prefix)].lower() != prefix.lower():
            return None
        rest = msg[len(prefix):]
        if rest == "":
            return ""
        if rest[0] not in (" ", "\t", "\u3000"):
            return None
        return rest[1:]

    def _get_console_triggers(self):
        """取控制台命令注册表；兼容宿主暴露 API 的几种写法。"""
        frame = self.frame
        getter = getattr(frame, "get_console_cmd_triggers", None)
        if callable(getter):
            try:
                return list(getter() or [])
            except Exception:
                return []
        manager = getattr(frame, "cmd_manager", None)
        getter = getattr(manager, "get_console_cmd_triggers", None)
        if callable(getter):
            try:
                return list(getter() or [])
            except Exception:
                return []
        return list(getattr(manager, "triggers", []) or [])

    def _find_trigger(self, command):
        for item in self._get_console_triggers():
            for trigger in item.get("triggers") or []:
                if command == trigger or command.startswith(trigger + " "):
                    return item
        return None

    def _show_help(self, player):
        triggers = self._get_console_triggers()
        if not triggers:
            self._safe_show(player, "§6当前没有已注册的控制台命令")
            return
        self._safe_show(player, "§6可用命令 (前缀 %s):" % self.prefix)
        for item in triggers:
            names = " / ".join(item.get("triggers") or [])
            line = "§f  %s %s" % (self.prefix, names)
            arg_prompt = item.get("arg_prompt")
            if arg_prompt:
                line += " " + str(arg_prompt)
            _, usage = self._normalize_trigger(item)
            if usage:
                line += " §7- " + usage
            self._safe_show(player, line)

    def _show_diag(self, player):
        """输出运行状态，用于排查插件 on_inject / 控制台命令未注册的问题。"""
        lines = []
        try:
            from tooldelta import frame as frame_mod

            names = sorted(frame_mod._plugins.keys())
            events = frame_mod.event_cbs._events
            lines.append(
                "插件 %d 个: %s" % (len(names), ", ".join(names))
            )
            lines.append(
                "回调: preload=%d active=%d"
                % (sum(len(v) for v in events.get("on_preload_cbs", {}).values()),
                   sum(len(v) for v in events.get("on_active_cbs", {}).values()))
            )
            lines.append(
                "封禁系统: %s" % ("已加载" if "封禁系统" in names else "未加载")
            )
            chatbar = None
            for inst in frame_mod._plugins.values():
                if hasattr(inst, "chatbar_triggers"):
                    chatbar = inst
                    break
            if chatbar is None:
                lines.append("聊天栏菜单: 未找到")
            else:
                total = len(chatbar.chatbar_triggers)
                has_ban = any(
                    "ban" in (getattr(t, "triggers", None) or [])
                    for t in chatbar.chatbar_triggers
                )
                lines.append(
                    "聊天栏菜单: %d 条, ban=%s" % (total, "有" if has_ban else "无")
                )
        except Exception as err:
            lines.append("插件信息读取失败: %s" % err)
        try:
            import python_compat.bootstrap as bs

            lines.append(
                "生命周期: preload=%s active=%s spawn=%s"
                % (bs._preload_done, bs._active_done, bs._spawn_seen)
            )
        except Exception as err:
            lines.append("生命周期读取失败: %s" % err)
        lines.append("控制台命令: %d 条" % len(self._get_console_triggers()))
        for line in lines:
            self._safe_show(player, "§7" + line)

    def _normalize_trigger(self, item):
        """兼容两种注册参数顺序, 返回 (处理函数, 用法说明)。"""
        handler = item.get("on_trigger")
        usage = item.get("usage")
        if not callable(handler) and callable(usage):
            handler, usage = usage, handler
        if not isinstance(usage, str):
            usage = "" if usage is None else str(usage)
        return handler, usage

    def _execute_trigger(self, item, command):
        handler, _ = self._normalize_trigger(item)
        if not callable(handler):
            raise TypeError("控制台命令没有可调用的处理函数")
        arg = ""
        for trigger in item.get("triggers") or []:
            if command == trigger:
                arg = ""
                break
            if command.startswith(trigger + " "):
                arg = command[len(trigger) + 1:].strip()
                break
        return handler(arg)

    # ---------------- 命令会话 ----------------
    def _run_session(self, player, trigger_item, command):
        # ``fmts`` 在兼容层里既可能是模块、也可能是 _Fmt 实例：
        # 两种形态都取到真正承载 _write 的类，避免属性缺失导致会话直接崩掉。
        fmt_cls = getattr(fmts, "_Fmt", None)
        if not isinstance(fmt_cls, type):
            fmt_cls = type(fmts)
        original_write = getattr(fmt_cls, "_write", None)
        original_input = builtins.input
        plugin = self
        self._session_thread_id = threading.get_ident()

        def session_input(prompt=""):
            if threading.get_ident() != plugin._session_thread_id:
                return original_input(prompt)
            if prompt:
                plugin._safe_show(player, prompt)
            response = game_utils.waitMsg(player.name, plugin.input_timeout)
            if response is None:
                plugin._safe_show(player, "§c等待输入超时, 命令已结束")
                return ""
            return str(response)

        def session_write(fmt_self, content, fallback_stream):
            original_write(fmt_self, content, fallback_stream)
            if not plugin.forward_output:
                return
            if threading.get_ident() != plugin._session_thread_id:
                return
            plugin._safe_show(player, content)

        try:
            builtins.input = session_input
            if original_write is not None:
                fmt_cls._write = session_write
            self._execute_trigger(trigger_item, command)
        except Exception as err:
            self._safe_show(player, "§c执行命令时出错: %s" % err)
        finally:
            # 只在「我们的补丁还在原位」时还原：builtins.input / _Fmt._write 是
            # **进程级全局状态**，会话期间别的插件也可能替换它们。无条件写回
            # 旧值会把对方的补丁一起抹掉（插件之间互相踩），所以先比对身份。
            if builtins.input is session_input:
                builtins.input = original_input
            if original_write is not None and fmt_cls._write is session_write:
                fmt_cls._write = original_write
            self._session_thread_id = None
            try:
                self._session_lock.release()
            except RuntimeError:
                pass

    def _safe_show(self, player, message):
        try:
            player.show(str(message))
        except Exception:
            pass


entry = plugin_entry(InGameConsolePlugin, "游戏内控制台命令")
