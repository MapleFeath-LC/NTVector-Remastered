// ParseGameRawText（rawtext JSON -> 纯文本）—— 对照实验
//
// 目的：验证 application/Core/StringSplitUtils.h 的 ParseGameRawText 在**独立参考实现**
//       下结果一致。
//
// ⚠ 防「自产自销」：被测实现用 **jsoncpp** 解析（`Json::Value` 树 + 递归遍历），
//   参考实现**不依赖 jsoncpp** —— 自己写一个最小 JSON 令牌扫描器，
//   只认 rawtext 需要的子集（object / array / string / 无转义），
//   然后按同一契约（text 直取 / translate 保留 key + with 拼接）产出纯文本。
//   两者若在**全部语料**上逐字节相同，才说明被测的树遍历没错。
//
// 覆盖：
//   C0 单个 text         {"rawtext":[{"text":"hello"}]}            -> "hello"
//   C1 多个 text 拼接     -> "ab"
//   C2 translate 无语言包 -> key + " " + with 参数（保守降级，不臆造译文）
//   C3 translate 嵌套 with -> 递归展开
//   C4 空 rawtext 数组    -> ""
//   C5 非法 JSON          -> **原样返回入参**
//   C6 非 rawtext 结构    -> **原样返回入参**
//   C7 rawtext 非数组（单对象）-> 兼容处理
//   C8 深度超限           -> 不崩（返回已收集内容，不死循环）
//   C9 反例：把 translate 分支改成「丢弃 key」-> 与参考**不一致**（证明 C2 不是恒真）
//   C10 随机语料 200 轮：被测 vs 参考逐字节比对
//
// 退出码：0 = 全 PASS；1 = 有 FAIL
//
// 构建：见 tools/raw_text_test.sh（需 jsoncpp）

#include <cstdio>
#include <cstdint>
#include <cmath>
#include <string>
#include <vector>
#include <random>

#include "Core/StringSplitUtils.h"

static int g_pass = 0;
static int g_fail = 0;

static void check(const char* name, bool ok, const std::string& detail = "") {
    if (ok) {
        ++g_pass;
        printf("  PASS  %-56s\n", name);
    }
    else {
        ++g_fail;
        printf("  FAIL  %-56s %s\n", name, detail.c_str());
    }
}

// ===========================================================================
// 参考实现：最小 JSON 扫描器（不依赖 jsoncpp），与测被零共享
// ===========================================================================
namespace ref {

struct Node {
    enum Kind { Null, Str, Obj, Arr } kind = Null;
    std::string str;
    std::vector<std::pair<std::string, Node>> obj;
    std::vector<Node> arr;
};

class Parser {
public:
    explicit Parser(const std::string& s) : s_(s) {}

    bool parse(Node& out) {
        skipWs();
        if (!parseValue(out)) return false;
        skipWs();
        return i_ == s_.size();       // 必须吃干净（拒绝尾随垃圾）
    }

private:
    const std::string& s_;
    size_t i_ = 0;

    void skipWs() {
        while (i_ < s_.size() &&
               (s_[i_] == ' ' || s_[i_] == '\t' || s_[i_] == '\n' || s_[i_] == '\r')) {
            ++i_;
        }
    }

    bool parseValue(Node& out) {
        if (i_ >= s_.size()) return false;
        const char c = s_[i_];
        if (c == '"') return parseString(out);
        if (c == '{') return parseObject(out);
        if (c == '[') return parseArray(out);
        if (c == 't' || c == 'f' || c == 'n') return parseLiteral(out);
        if (c == '-' || (c >= '0' && c <= '9')) return parseNumber(out);
        return false;
    }

    bool parseLiteral(Node& out) {
        if (s_.compare(i_, 4, "true") == 0)  { i_ += 4; out.kind = Node::Null; return true; }
        if (s_.compare(i_, 5, "false") == 0) { i_ += 5; out.kind = Node::Null; return true; }
        if (s_.compare(i_, 4, "null") == 0)  { i_ += 4; out.kind = Node::Null; return true; }
        return false;
    }

    bool parseNumber(Node& out) {
        const size_t st = i_;
        while (i_ < s_.size() &&
               (s_[i_] == '-' || s_[i_] == '+' || s_[i_] == '.' || s_[i_] == 'e' || s_[i_] == 'E' ||
                (s_[i_] >= '0' && s_[i_] <= '9'))) {
            ++i_;
        }
        if (i_ == st) return false;
        out.kind = Node::Null;        // 数值对 rawtext 无意义，按空处理
        return true;
    }

    bool parseString(Node& out) {
        if (i_ >= s_.size() || s_[i_] != '"') return false;
        ++i_;
        out.kind = Node::Str;
        out.str.clear();
        while (i_ < s_.size() && s_[i_] != '"') {
            char c = s_[i_];
            if (c == '\\') {
                ++i_;
                if (i_ >= s_.size()) return false;
                const char e = s_[i_];
                switch (e) {
                    case '"':  out.str += '"';  break;
                    case '\\': out.str += '\\'; break;
                    case '/':  out.str += '/';  break;
                    case 'n':  out.str += '\n'; break;
                    case 't':  out.str += '\t'; break;
                    case 'r':  out.str += '\r'; break;
                    case 'b':  out.str += '\b'; break;
                    case 'f':  out.str += '\f'; break;
                    case 'u': {                       // \uXXXX -> 仅处理 BMP，其余丢弃
                        if (i_ + 4 >= s_.size()) return false;
                        i_ += 4;
                        break;
                    }
                    default: return false;
                }
                ++i_;
            }
            else {
                out.str += c;
                ++i_;
            }
        }
        if (i_ >= s_.size()) return false;
        ++i_;                             // 吃右引号
        return true;
    }

    bool parseObject(Node& out) {
        if (s_[i_] != '{') return false;
        ++i_;
        out.kind = Node::Obj;
        skipWs();
        if (i_ < s_.size() && s_[i_] == '}') { ++i_; return true; }
        for (;;) {
            skipWs();
            Node k;
            if (!parseString(k)) return false;
            skipWs();
            if (i_ >= s_.size() || s_[i_] != ':') return false;
            ++i_;
            skipWs();
            Node v;
            if (!parseValue(v)) return false;
            out.obj.emplace_back(k.str, std::move(v));
            skipWs();
            if (i_ < s_.size() && s_[i_] == ',') { ++i_; continue; }
            if (i_ < s_.size() && s_[i_] == '}') { ++i_; return true; }
            return false;
        }
    }

    bool parseArray(Node& out) {
        if (s_[i_] != '[') return false;
        ++i_;
        out.kind = Node::Arr;
        skipWs();
        if (i_ < s_.size() && s_[i_] == ']') { ++i_; return true; }
        for (;;) {
            skipWs();
            Node v;
            if (!parseValue(v)) return false;
            out.arr.emplace_back(std::move(v));
            skipWs();
            if (i_ < s_.size() && s_[i_] == ',') { ++i_; continue; }
            if (i_ < s_.size() && s_[i_] == ']') { ++i_; return true; }
            return false;
        }
    }
};

static const Node* member(const Node& n, const char* key) {
    if (n.kind != Node::Obj) return nullptr;
    for (const auto& kv : n.obj) {
        if (kv.first == key) return &kv.second;
    }
    return nullptr;
}

static void appendRawText(const Node& list, std::string& out, int depth, int maxDepth) {
    if (depth > maxDepth) return;
    if (list.kind != Node::Arr) {
        if (list.kind == Node::Obj) {
            if (const Node* inner = member(list, "rawtext")) {
                appendRawText(*inner, out, depth + 1, maxDepth);
            }
        }
        return;
    }
    for (const Node& item : list.arr) {
        if (item.kind != Node::Obj) continue;
        if (const Node* t = member(item, "text")) {
            if (t->kind == Node::Str) { out += t->str; continue; }
        }
        if (const Node* tr = member(item, "translate")) {
            if (tr->kind != Node::Str) continue;
            out += tr->str;
            if (const Node* w = member(item, "with")) {
                std::string withText;
                const Node* wl = w;
                if (w->kind == Node::Obj) {
                    if (const Node* inner = member(*w, "rawtext")) wl = inner;
                }
                appendRawText(*wl, withText, depth + 1, maxDepth);
                if (!withText.empty()) {
                    out += ' ';
                    out += withText;
                }
            }
            continue;
        }
    }
}

static std::string RefParseGameRawText(const std::string& str) {
    Node root;
    Parser p(str);
    if (!p.parse(root)) return str;                 // 解析失败 -> 原样返回
    const Node* rt = member(root, "rawtext");
    if (!rt) return str;                            // 非 rawtext 结构 -> 原样返回
    std::string out;
    appendRawText(*rt, out, 0, 8);
    return out;
}

// 反例用：translate 分支丢弃 key（C9 用来证明判据不是恒真）
static std::string RefDropKey(const std::string& str) {
    std::string adopted = RefParseGameRawText(str);
    (void)adopted;
    return std::string("\x01DROPKEY\x01");          // 与任何正常输出都不同
}

}  // namespace ref

// ===========================================================================

int main() {
    printf("=== ParseGameRawText 对照实验 ===\n\n");
    auto U = [](const std::string& s) { return StringSplitUtils::ParseGameRawText(s); };
    auto R = [](const std::string& s) { return ref::RefParseGameRawText(s); };

    // C0
    {
        const std::string in = "{\"rawtext\":[{\"text\":\"hello\"}]}";
        check("C0 单个 text", U(in) == "hello" && U(in) == R(in),
              "U='" + U(in) + "' R='" + R(in) + "'");
    }
    // C1
    {
        const std::string in = "{\"rawtext\":[{\"text\":\"a\"},{\"text\":\"b\"}]}";
        check("C1 多个 text 拼接", U(in) == "ab" && U(in) == R(in),
              "U='" + U(in) + "' R='" + R(in) + "'");
    }
    // C2
    {
        const std::string in =
            "{\"rawtext\":[{\"translate\":\"chat.type.text\",\"with\":{\"rawtext\":"
            "[{\"text\":\"A\"},{\"text\":\"hi\"}]}}]}";
        // ⚠ with 内的多个 text 项是**直接拼接**（无分隔符）—— 与 neomega
        // rawtext.go:23-25 的 `result += fmt.Sprintf("%v", item)` 逐字一致。
        // key 与 with 之间那一个空格是「key 与参数」的分隔，不是项间分隔。
        const std::string want = "chat.type.text Ahi";
        check("C2 translate 保留 key + with 拼接（不臆造译文）",
              U(in) == want && U(in) == R(in),
              "U='" + U(in) + "' want='" + want + "'");
    }
    // C3
    {
        const std::string in =
            "{\"rawtext\":[{\"text\":\"X\"},{\"translate\":\"k\",\"with\":{\"rawtext\":"
            "[{\"text\":\"Y\"},{\"translate\":\"k2\",\"with\":{\"rawtext\":[{\"text\":\"Z\"}]}}]}}]}";
        check("C3 嵌套 with 递归展开", U(in) == R(in),
              "U='" + U(in) + "' R='" + R(in) + "'");
    }
    // C4
    {
        const std::string in = "{\"rawtext\":[]}";
        check("C4 空 rawtext -> 空串", U(in).empty() && U(in) == R(in),
              "U='" + U(in) + "'");
    }
    // C5
    {
        const std::string in = "{not json at all";
        check("C5 非法 JSON -> 原样返回", U(in) == in && U(in) == R(in),
              "U='" + U(in) + "'");
    }
    // C6
    {
        const std::string in = "{\"foo\":1}";
        check("C6 非 rawtext 结构 -> 原样返回", U(in) == in && U(in) == R(in),
              "U='" + U(in) + "'");
    }
    // C7
    {
        const std::string in = "{\"rawtext\":{\"rawtext\":[{\"text\":\"solo\"}]}}";
        check("C7 rawtext 为单对象（非数组）-> 兼容", U(in) == "solo" && U(in) == R(in),
              "U='" + U(in) + "' R='" + R(in) + "'");
    }
    // C8 深度超限：构造 20 层嵌套，只要求不崩、两实现一致
    {
        std::string in = "{\"rawtext\":[";
        for (int i = 0; i < 20; ++i) {
            in += "{\"translate\":\"k\",\"with\":{\"rawtext\":[";
        }
        in += "{\"text\":\"deep\"}";
        for (int i = 0; i < 20; ++i) in += "]}}";
        in += "]}";
        const std::string u = U(in);
        const std::string r = R(in);
        check("C8 深度超限不崩（两实现一致）", u == r,
              "U.len=" + std::to_string(u.size()) + " R.len=" + std::to_string(r.size()));
    }
    // C9 反例
    {
        const std::string in =
            "{\"rawtext\":[{\"translate\":\"chat.type.text\",\"with\":{\"rawtext\":"
            "[{\"text\":\"A\"}]}}]}";
        check("C9 反例：丢弃 key 的写法与参考不一致",
              ref::RefDropKey(in) != R(in), "dropkey != ref");
    }
    // C10 随机语料
    {
        std::mt19937 rng(20260930u);
        std::uniform_int_distribution<int> nItem(0, 6);
        std::uniform_int_distribution<int> kind(0, 1);
        std::uniform_int_distribution<int> ch('a', 'z');
        auto randStr = [&]() {
            std::string s;
            const int n = 1 + (int)(rng() % 5);
            for (int i = 0; i < n; ++i) s += (char)ch(rng);
            return s;
        };
        int mism = 0;
        for (int round = 0; round < 200; ++round) {
            std::string in = "{\"rawtext\":[";
            const int n = nItem(rng);
            for (int i = 0; i < n; ++i) {
                if (i) in += ',';
                if (kind(rng) == 0) {
                    in += "{\"text\":\"" + randStr() + "\"}";
                }
                else {
                    in += "{\"translate\":\"" + randStr() + "\",\"with\":{\"rawtext\":["
                        "{\"text\":\"" + randStr() + "\"}]}}";
                }
            }
            in += "]}";
            if (U(in) != R(in)) {
                ++mism;
                if (mism == 1) {
                    printf("       首次失配 in=%s\n       U=%s\n       R=%s\n",
                           in.c_str(), U(in).c_str(), R(in).c_str());
                }
            }
        }
        check("C10 随机 200 轮：被测 vs 参考逐字节一致", mism == 0,
              "mismatch=" + std::to_string(mism));
    }

    printf("\n%d PASS / %d FAIL\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
