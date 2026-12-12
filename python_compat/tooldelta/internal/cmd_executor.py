# -*- coding: utf-8 -*-
"""控制台命令管理（兼容 ``tooldelta.internal.cmd_executor``）。"""


class ConsoleCmdManager(object):
    def __init__(self, frame=None):
        self.frame = frame
        self.triggers = []

    def add_console_cmd_trigger(self, triggers, arg_prompt, on_trigger,
                                usage=None, **kwargs):
        if self.frame is not None:
            return self.frame.cmd_manager.add_console_cmd_trigger(
                triggers, arg_prompt, usage=usage, on_trigger=on_trigger,
                **kwargs)
        if isinstance(triggers, str):
            triggers = [triggers]
        self.triggers.append({
            "triggers": list(triggers),
            "arg_prompt": arg_prompt,
            "on_trigger": on_trigger,
            "usage": usage,
        })

    def process_console_input(self, text):
        for item in self.triggers:
            for trigger in item["triggers"]:
                if text == trigger or text.startswith(trigger + " "):
                    return item["on_trigger"](text[len(trigger):].strip())
        return None


__all__ = ["ConsoleCmdManager"]
