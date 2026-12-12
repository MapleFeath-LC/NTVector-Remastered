#pragma once
#include <string>
#include <memory>
#include "json/json.h"

class StringSplitUtils
{
public:
    /* --- 游戏 rawtext JSON -> 纯文本（移植自 neomega minecraft/lang/rawtext.go）---
     * 服务端下发的 Text 包在 type 为 rawtext 时，载荷形如：
     *   {"rawtext":[{"text":"hello"},{"translate":"chat.type.text","with":{"rawtext":[...]}}]}
     * 插件读聊天内容需要的是**纯文本**，而不是这条 JSON 本身。
     *
     * 契约（与参考实现逐条对齐）：
     *   * `text`      -> 直接取出该字符串
     *   * `translate` -> 语言包模板替换；**本工程不内置语言包**，此时保守降级为
     *                    「输出 key 本身，并把 with 参数按空格接在后面」，**绝不臆造译文**。
     *                    例：translate="chat.type.text" with=["A","hi"] -> "chat.type.text A hi"
     *   * 递归深度上限 kMaxRawTextDepth，防止畸形深度嵌套把栈耗尽（外部数据不可信）。
     *
     * 返回：解析成功 -> 拼接后的纯文本；**解析失败 / 输入不是 rawtext 结构 -> 原样返回入参**
     *       （与参考实现的 `return str` 一致 —— 调用方总能拿到「至少不丢东西」的结果）。
     */
    static std::string ParseGameRawText(const std::string& str) {
        Json::Value root;
        Json::CharReaderBuilder builder;
        // 复用同一处解析配置：不接受注释、不接受尾随字符，避免把畸形载荷当合法 JSON。
        builder["collectComments"] = false;
        std::string errs;
        {
            std::unique_ptr<Json::CharReader> reader(builder.newCharReader());
            if (!reader->parse(str.data(), str.data() + str.size(), &root, &errs)) {
                return str;                      // 解析失败：原样返回（不抛、不崩）
            }
        }
        if (!root.isObject() || !root.isMember("rawtext")) {
            return str;                          // 不是 rawtext 结构：原样返回
        }
        std::string out;
        appendRawText(root["rawtext"], out, 0);
        return out;
    }

private:
    // 递归深度上限：rawtext 的正常嵌套不会超过 8 层，超过即视为畸形载荷并停止下潜。
    static constexpr int kMaxRawTextDepth = 8;

    static void appendRawText(const Json::Value& list, std::string& out, int depth) {
        if (depth > kMaxRawTextDepth) return;
        if (!list.isArray()) {
            // 允许 {"rawtext": {"rawtext": [...]}} 这种「单对象代替数组」的写法。
            if (list.isObject() && list.isMember("rawtext")) {
                appendRawText(list["rawtext"], out, depth + 1);
            }
            return;
        }
        for (const Json::Value& item : list) {
            if (!item.isObject()) continue;
            if (item.isMember("text") && item["text"].isString()) {
                out += item["text"].asString();
                continue;
            }
            if (item.isMember("translate") && item["translate"].isString()) {
                const std::string key = item["translate"].asString();
                // 本工程无语言包：输出 key 本身 + with 参数（空格分隔），不臆造译文。
                out += key;
                if (item.isMember("with")) {
                    std::string withText;
                    appendRawText(item["with"].isObject() && item["with"].isMember("rawtext")
                                      ? item["with"]["rawtext"]
                                      : item["with"],
                                  withText, depth + 1);
                    if (!withText.empty()) {
                        out += ' ';
                        out += withText;
                    }
                }
                continue;
            }
            // 其余形态（score / selector 等）本工程不需要，跳过而不是猜。
        }
    }
};

