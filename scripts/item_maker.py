# -*- coding: utf-8 -*-
import os
import json
import threading
import engine
import neolib
import tooldelta


def _print_inf(msg):
    engine.message("", msg)


def _print_err(msg):
    engine.message("", "§c" + msg)


def _print_suc(msg):
    engine.message("", "§a" + msg)


class Item:
    def __init__(self, name, item_id, data, tag):
        self.name = name
        self.id = item_id
        self.data = data
        self.tag = tag


_DATA_PATH = os.path.dirname(os.path.abspath(__file__))


def _make_items_thread(items):
    try:
        pos = json.loads(neolib.get_player_pos())
        x, y, z = int(pos["x"]), int(pos["y"]), int(pos["z"])
        tooldelta.sendwocmd("setblock %d %d %d bedrock" % (x, y - 1, z))
        tooldelta.sendwocmd(
            'setblock %d %d %d anvil ["minecraft:cardinal_direction"="north","damage"="undamaged"]'
            % (x, y, z)
        )
        bot_name = tooldelta.bot_name()
        anvil_rid = neolib.get_block_runtime_id("anvil")
        for item in items:
            if not item.name.startswith("§r"):
                item.name = "§r" + item.name
            tag_str = json.dumps(item.tag, ensure_ascii=False) if item.tag else ""
            result = tooldelta.sendcmd(
                "replaceitem entity @a[name=%s] slot.hotbar 0 %d 1 %d %s"
                % (bot_name, item.id, item.data, tag_str),
                True, 30,
            )
            if result is None:
                _print_err("物品制作：制作失败，无法执行replaceitem指令")
                return
            err = neolib.rename_item_with_anvil(x, y, z, anvil_rid, 0, item.name.encode("utf-8"))
            if err:
                _print_err("物品制作失败: %s" % err.decode("utf-8"))
                return
        _print_suc("全部物品制作完成")
    except Exception as e:
        _print_err("制作失败: %s" % str(e))


class TDItemMaker:
    name = "特殊物品制作器"
    author = "SuperScript"
    version = "0.0.4"

    def __init__(self):
        self._last_menu_resp = None

    def on_inject(self):
        engine.register(self._on_text, "on_text")

    def _on_text(self, args):
        try:
            _, _, msg = args
            if not isinstance(msg, str):
                msg = msg.decode("utf-8", "replace")
            msg = msg.strip()
            if msg in ("mkitem", "制作物品"):
                self._show_menu()
        except Exception:
            pass

    def _show_menu(self):
        try:
            all_files = os.listdir(_DATA_PATH)
        except Exception:
            all_files = []
        fs = []
        for f in all_files:
            if not f.endswith(".json"):
                continue
            path = os.path.join(_DATA_PATH, f)
            try:
                with open(path) as fp:
                    ct = json.load(fp)
                if isinstance(ct, list) and len(ct) > 0 and "ID" in ct[0]:
                    fs.append(f)
            except Exception:
                continue
        if not fs:
            _print_inf("未找到物品文件，请在脚本目录下放入JSON物品数据文件")
            return
        for i, file in enumerate(fs):
            _print_inf("%d - %s" % (i + 1, file))
        resp = input("请输入序号以选择:")
        try:
            resp = int(resp)
        except (ValueError, TypeError):
            _print_err("无效选项")
            return
        if resp not in range(1, len(fs) + 1):
            _print_err("无效选项")
            return
        path = os.path.join(_DATA_PATH, fs[resp - 1])
        try:
            with open(path) as f:
                content = f.read()
            items = self._parse_to_items(fs[resp - 1], content)
        except Exception as e:
            _print_err(str(e))
            return
        t = threading.Thread(target=_make_items_thread, args=(items,))
        t.daemon = True
        t.start()

    def _parse_to_items(self, filename, content):
        try:
            ct = json.loads(content)
        except ValueError as e:
            raise ValueError("解析 %s 失败: %s" % (filename, str(e)))
        if not isinstance(ct, list):
            raise ValueError("解析 %s 失败: 期望 JSON 数组" % filename)
        items = []
        for c in ct:
            items.append(Item(
                name=c["名称"],
                item_id=c["ID"],
                data=c["特殊值"],
                tag=c.get("标签属性"),
            ))
        return items


_plugin = TDItemMaker()
_plugin.on_inject()
