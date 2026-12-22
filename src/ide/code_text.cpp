#include "ide/code_text.h"

#include <algorithm>
#include <optional>
#include <utility>

#include "ide/gbk.h"
#include "text.h"

namespace code_text {
namespace {

constexpr std::string_view kSub = ".子程序";
constexpr std::string_view kAssembly = ".程序集";
constexpr std::string_view kAssemblyVar = ".程序集变量";

// 这一行是不是 keyword 声明：关键字后面要么结束，要么是空格。
bool IsDeclaration(std::string_view line, std::string_view keyword) {
    return line.starts_with(keyword) && (line.size() == keyword.size() || line[keyword.size()] == ' ');
}

std::string_view Trim(std::string_view text) {
    const auto first = text.find_first_not_of(' ');
    return first == std::string_view::npos ? std::string_view() : text.substr(first, text.find_last_not_of(' ') - first + 1);
}

std::string At(int line) {
    return "第 " + std::to_string(line) + " 行";
}

// ---------------------------------------------------------------- 比较

// IDE 有个毛病：屏蔽的“.' 判断开始 (…)”会输出成“.判断开始断 (…)”，因为它把开头的“' 判”当成“判断”换掉了。
// 两种写法是同一条语句，统一成前一种。
std::string FixMaskedSwitch(std::string_view line) {
    static const std::pair<std::string, std::string> kForms[] = {
        {".判断开始断", ".' 判断开始"}, {ToGbk(L".判断开始断"), ToGbk(L".' 判断开始")}};
    for (const auto& [wrong, right] : kForms) {
        if (line.starts_with(wrong)) {
            return right + std::string(line.substr(wrong.size()));
        }
    }
    return std::string(line);
}

// 去掉 IDE 会重新排版的部分。空行得到空串。
std::string Normalize(std::string_view line) {
    if (line.ends_with('\r')) {
        line.remove_suffix(1);
    }
    line = Trim(line);
    if (!line.starts_with('.') || line.find('(') != std::string_view::npos) {
        return FixMaskedSwitch(line);
    }
    // 声明行：去掉逗号两边的空格，再去掉末尾多余的逗号。流程语句都有括号，不会走到这里。
    std::string result;
    for (const char c : line) {
        if (c == ',') {
            while (result.ends_with(' ')) {
                result.pop_back();
            }
        }
        if (c != ' ' || !result.ends_with(',')) {
            result += c;
        }
    }
    while (result.ends_with(',') || result.ends_with(' ')) {
        result.pop_back();
    }
    return result;
}

// 依次给出不是空行的行。
class CodeLines {
public:
    explicit CodeLines(std::string_view text) : lines_(Lines(text)) { Next(); }
    void Next() {
        do {
            ++index_;
            current_ = done() ? std::string() : Normalize(lines_[index_ - 1]);
        } while (!done() && current_.empty());
    }
    bool done() const { return index_ > lines_.size(); }
    const std::string& current() const { return current_; }
    int line() const { return done() ? 0 : static_cast<int>(index_); }

private:
    const std::vector<std::string_view> lines_;
    std::size_t index_ = 0;
    std::string current_;
};

// ---------------------------------------------------------------- 切分声明块

struct Block {
    std::vector<std::string_view> lines;  // 不含用来分隔下一个声明的那个空行
    int first_line = 0;
};

struct Page {
    std::string_view head;       // “.程序集”那一行，只有代码页有
    std::vector<Block> vars;     // 程序集变量，每个一行
    std::vector<Block> blocks;
};

std::string_view KeywordOf(project::PageType type) {
    switch (type) {
        case project::PageType::kCode: return kSub;
        case project::PageType::kDataType: return ".数据类型";
        case project::PageType::kGlobalVar: return ".全局变量";
        case project::PageType::kDllCommand: return ".DLL命令";
        default: return {};
    }
}

std::string Split(project::PageType type, std::string_view text, Page& page) {
    const std::string_view keyword = KeywordOf(type);
    const bool is_code = type == project::PageType::kCode;
    int number = 0;
    for (const std::string_view line : Lines(text)) {
        ++number;
        if (IsDeclaration(line, ".支持库")) {
            return At(number) + "是“.支持库”。写入页面不能增减支持库，请去掉这一行";
        }
        if (IsDeclaration(line, keyword)) {
            page.blocks.push_back({{line}, number});
        } else if (!page.blocks.empty()) {
            page.blocks.back().lines.push_back(line);
        } else if (is_code && page.head.empty() && IsDeclaration(line, kAssembly)) {
            page.head = line;
        } else if (is_code && !page.head.empty() && IsDeclaration(line, kAssemblyVar)) {
            page.vars.push_back({{line}, number});
        } else if (!Trim(line).empty() && !(page.head.empty() && IsDeclaration(line, ".版本"))) {
            return At(number) + "不属于任何声明。" +
                   (is_code ? "代码页要以“.程序集”开头，接着是程序集变量，再是子程序"
                            : "这一页只能有“" + std::string(keyword) + "”");
        }
    }
    if (is_code && page.head.empty()) {
        return "缺少“.程序集”行，请保留它原来的内容";
    }
    // 声明之间的一个空行是分隔；再多的空行是子程序末尾的空语句，要保留。
    for (std::size_t i = 0; i + 1 < page.blocks.size(); ++i) {
        std::vector<std::string_view>& lines = page.blocks[i].lines;
        if (lines.size() > 1 && lines.back().empty()) {
            lines.pop_back();
        }
    }
    return {};
}

// ---------------------------------------------------------------- 生成改动

// 去掉两头相同的部分。whole_item 表示不能只插入，至少要连带换掉相邻的一项。
void Compare(const std::vector<Block>& before, const std::vector<Block>& after, bool whole_item,
             project::BlockChange& change) {
    const auto same = [](const Block& a, const Block& b) { return a.lines == b.lines; };
    int first = 0;
    int old_end = static_cast<int>(before.size());
    int new_end = static_cast<int>(after.size());
    while (first < old_end && first < new_end && same(before[first], after[first])) {
        ++first;
    }
    while (old_end > first && new_end > first && same(before[old_end - 1], after[new_end - 1])) {
        --old_end;
        --new_end;
    }
    if (whole_item && old_end == first && new_end > first && !before.empty()) {
        if (first > 0) {
            --first;
        } else {
            ++old_end;
            ++new_end;
        }
    }
    change.first = first;
    change.removed = old_end - first;
    change.added = new_end - first;
}

// 流程语句以点开头，但这些只是标记，不是单独的语句。
bool IsFlow(std::string_view line) {
    if (!line.starts_with('.')) {
        return false;
    }
    constexpr std::string_view kNotFlow[] = {kSub, ".参数", ".局部变量", ".如果真结束", ".否则", ".如果结束", ".默认", ".判断结束"};
    return std::ranges::none_of(kNotFlow, [&](auto word) { return IsDeclaration(line, word); });
}

// 把要写入的声明块转成 GBK。
std::string Encode(const std::vector<Block>& blocks, project::BlockChange& change) {
    int flows = 0;
    for (int i = change.first; i < change.first + change.added; ++i) {
        if (i > change.first && blocks[i].lines.size() + blocks[i - 1].lines.size() > 2) {
            change.text += "\r\n";  // 声明块之间空一行；只有一行的变量之间不空，否则会多出空语句
        }
        int number = blocks[i].first_line;
        for (const std::string_view line : blocks[i].lines) {
            for (const char c : line) {
                if (c == '\t') {
                    return At(number) + "有制表符，IDE 会把它改掉。请换成空格";
                }
                if (static_cast<unsigned char>(c) < 0x20 || c == 0x7F) {
                    return At(number) + "有控制字符，IDE 会从这里截断。请去掉它";
                }
            }
            const std::string_view statement = Trim(line);
            const std::string unmasked = Unmask(statement);
            if (!unmasked.empty()) {
                change.masked.push_back(flows);
            }
            flows += IsFlow(statement) ? 1 : 0;
            std::string bad;
            const std::optional<std::string> gbk = Utf8ToGbk(unmasked.empty() ? line : std::string_view(unmasked), bad);
            if (!gbk) {
                return At(number) + "的“" + bad + "”不在 GBK 字符集里，易语言源码不能保存它";
            }
            change.text += *gbk;
            change.text += "\r\n";
            ++number;
        }
    }
    return {};
}

}  // namespace

std::string Unmask(std::string_view line) {
    constexpr std::string_view kMask = ".' ";
    const std::string statement = FixMaskedSwitch(Trim(line));
    return statement.starts_with(kMask) ? "." + statement.substr(kMask.size()) : std::string();
}

std::string ShowMaskedSwitch(std::string_view text) {
    static const std::string kWrong[] = {".判断开始断 (", ToGbk(L".判断开始断 (")};
    std::string shown;
    for (std::string_view line : Lines(text)) {
        const bool more = line.data() + line.size() < text.data() + text.size();
        const std::size_t indent = std::min(line.find_first_not_of(' '), line.size());
        shown += line.substr(0, indent);
        line.remove_prefix(indent);
        // 带着后面的括号才算语句行。
        const bool wrong = std::ranges::any_of(kWrong, [&](const std::string& each) { return line.starts_with(each); });
        shown += wrong ? FixMaskedSwitch(line) : std::string(line);
        if (more) {
            shown += '\n';
        }
    }
    return shown;
}

std::vector<std::string_view> Lines(std::string_view text) {
    std::vector<std::string_view> lines;
    while (!text.empty()) {
        const auto end = text.find('\n');
        lines.push_back(text.substr(0, end));
        text.remove_prefix(end == std::string_view::npos ? text.size() : end + 1);
    }
    return lines;
}

std::vector<Item> Items(std::string_view text) {
    constexpr std::string_view kKeywords[] = {kSub,        kAssembly,   kAssemblyVar, ".数据类型", ".DLL命令",
                                              ".全局变量", ".常量", ".图片",      ".声音"};
    std::vector<Item> items;
    int number = 0;
    for (const std::string_view line : Lines(text)) {
        ++number;
        if (line.starts_with('.')) {
            const auto keyword = std::ranges::find_if(kKeywords, [&](auto word) { return IsDeclaration(line, word); });
            if (keyword != std::end(kKeywords)) {
                const std::string_view rest = line.substr(keyword->size());
                items.push_back({Trim(rest.substr(0, rest.find(','))), line, number, number, *keyword == kSub});
                continue;
            }
        }
        if (!items.empty() && !Trim(line).empty()) {
            items.back().last_line = number;
        }
    }
    return items;
}

std::string AsciiLower(std::string_view text) {
    std::string lower(text);
    for (char& c : lower) {
        if (c >= 'A' && c <= 'Z') {
            c += 'a' - 'A';
        }
    }
    return lower;
}

bool MatchWildcard(std::string_view pattern, std::string_view name) {
    const std::string p = AsciiLower(pattern);
    const std::string n = AsciiLower(name);
    // 一个 UTF-8 字符的长度，? 要跳过整个字符。
    const auto next = [&](std::size_t i) {
        ++i;
        while (i < n.size() && (n[i] & 0xC0) == 0x80) {
            ++i;
        }
        return i;
    };
    std::size_t i = 0;
    std::size_t j = 0;
    std::size_t star = std::string::npos;
    std::size_t retry = 0;
    while (j < n.size()) {
        if (i < p.size() && p[i] == '*') {
            star = i++;
            retry = j;
        } else if (i < p.size() && p[i] == '?') {
            ++i;
            j = next(j);
        } else if (i < p.size() && p[i] == n[j]) {
            ++i;
            ++j;
        } else if (star != std::string::npos) {
            i = star + 1;
            j = retry = next(retry);
        } else {
            return false;
        }
    }
    while (i < p.size() && p[i] == '*') {
        ++i;
    }
    return i == p.size();
}

Difference FirstDifference(std::string_view a, std::string_view b) {
    CodeLines x(a);
    CodeLines y(b);
    while (!x.done() && !y.done() && x.current() == y.current()) {
        x.Next();
        y.Next();
    }
    return {x.line(), y.line()};
}

bool SameCode(std::string_view a, std::string_view b) {
    const Difference difference = FirstDifference(a, b);
    return difference.line_a == 0 && difference.line_b == 0;
}

std::string PlanChange(project::PageType type, std::string_view old_text, std::string_view new_text,
                       project::PageChange& change) {
    if (KeywordOf(type).empty()) {
        return "这一页不能修改。目前只能修改程序集、类、全局变量、数据类型和 DLL 命令";
    }
    Page before;
    Page after;
    if (!Split(type, old_text, before).empty()) {
        return "这一页现在的内容不能按声明切分，没有修改";
    }
    if (std::string problem = Split(type, new_text, after); !problem.empty()) {
        return problem;
    }
    if (Normalize(before.head) != Normalize(after.head)) {
        return "不能通过写入页面修改“.程序集”行（名称、基类、公开和备注），请保留原来的内容：" + std::string(before.head);
    }
    change.var_count = static_cast<int>(before.vars.size());
    change.block_count = static_cast<int>(before.blocks.size());
    Compare(before.vars, after.vars, false, change.vars);
    const bool whole_item = type == project::PageType::kDataType || type == project::PageType::kDllCommand;
    Compare(before.blocks, after.blocks, whole_item, change.blocks);
    std::string problem = Encode(after.vars, change.vars);
    return problem.empty() ? Encode(after.blocks, change.blocks) : problem;
}

}  // namespace code_text
