// 页文本的纯文字处理：读出来的写法，以及插入、删除以后空行的个数。
#include <windows.h>

#include <algorithm>
#include <vector>

#include "check.h"
#include "ide/code_text.h"
#include "ide/folds.h"
#include "ide/gbk.h"
#include "ide/rename.h"
#include "text.h"

// 在 ide/workspace.cpp 里。
std::string MismatchProblem(std::string_view wanted, std::string_view actual);

namespace {

using Strings = std::vector<std::string>;

const std::string kTemp = "' 临时";
const std::string kVar = ".局部变量 新, 整数型";

Strings Split(const std::string& text) {
    const auto lines = code_text::Lines(text);
    return {lines.begin(), lines.end()};
}

std::string Join(const Strings& lines) {
    std::string text;
    for (const std::string& line : lines) {
        text += line + "\n";
    }
    return text;
}

// 在第 row 行（从 0 数）前面插入几行。
std::string Insert(const std::string& text, std::size_t row, const Strings& added) {
    Strings lines = Split(text);
    lines.insert(lines.begin() + static_cast<std::ptrdiff_t>(row), added.begin(), added.end());
    return Join(lines);
}

std::string Without(const std::string& text, const std::string& line) {
    Strings lines = Split(text);
    std::erase(lines, line);
    return Join(lines);
}

std::ptrdiff_t Blanks(const std::string& text) {
    return std::ranges::count(Split(text), std::string());
}

// IDE 会把这一页输出成什么样：声明后面、每个子程序前面各有一个分隔，一定要有的空行也在。
std::string Output(const std::string& text) {
    Strings heads(1);  // 第一项是第一个子程序之前的
    bool in_head = true;
    for (const std::string& line : Split(text)) {
        const bool is_sub = line.starts_with(".子程序");
        if (is_sub) {
            heads.emplace_back();
        }
        in_head = is_sub || (in_head && (heads.size() == 1 || line.empty() || line.starts_with(".参数") || line.starts_with(".局部变量")));
        if (in_head && !line.empty()) {
            heads.back() += line + "\n";
        }
    }
    std::string result = heads[0];
    const auto bodies = code_text::Bodies(text, true);
    for (std::size_t i = 0; i < bodies.size(); ++i) {
        result += "\n" + heads[i + 1] + "\n";
        for (const code_text::BodyLine& line : bodies[i]) {
            result += line.text + "\n";
        }
    }
    return result;
}

// 把页改成 wanted，返回写入以后读到的内容。改动的每一行也要和它一致。
std::string Write(const std::string& page, const std::string& wanted) {
    project::PageChange change;
    if (!code_text::PlanChange(project::PageType::kCode, page, wanted, change).empty()) {
        return "不能写入";
    }
    if (change.blocks.empty()) {
        return page;
    }
    const std::string arranged = code_text::MoveBlanks(wanted, change.moved);
    const auto bodies = code_text::Bodies(arranged, true);
    for (std::size_t i = 0; i < change.blocks.subs.size(); ++i) {
        const auto same = [](const project::CodeLine& line, const code_text::BodyLine& body) { return line.blank == body.text.empty(); };
        if (!std::ranges::equal(change.blocks.subs[i].lines, bodies[static_cast<std::size_t>(change.blocks.first) + i], same)) {
            return "要写的行和整页文本对不上";
        }
    }
    const std::string result = Output(arranged);
    // 主线程核对时用 GBK，结论要一样。
    std::string bad;
    const std::string gbk = Utf8ToGbk(wanted, bad).value_or(std::string());
    return code_text::SameCode(Utf8ToGbk(result, bad).value_or(std::string()), code_text::MoveBlanks(gbk, change.moved)) ? result : "GBK 的结果不同";
}

// 只改一个声明：和 edit_code_item 一样，换掉它的那几行，后面不归它的空行留着。
struct Item {
    std::string text;
    std::size_t first;
    std::size_t last;
};

Item ReadItem(const std::string& page, const std::string& name) {
    for (const code_text::Item& item : code_text::Items(page)) {
        if (item.name == name) {
            const Strings lines = Split(page);
            const auto first = static_cast<std::size_t>(item.first_line) - 1;
            const auto last = static_cast<std::size_t>(item.last_line);
            return {Join({lines.begin() + static_cast<std::ptrdiff_t>(first), lines.begin() + static_cast<std::ptrdiff_t>(last)}), first, last};
        }
    }
    return {};
}

std::string WriteItem(const std::string& page, const std::string& name, const std::string& text) {
    const Item item = ReadItem(page, name);
    Strings lines = Split(page);
    const Strings added = Split(text);
    lines.erase(lines.begin() + static_cast<std::ptrdiff_t>(item.first), lines.begin() + static_cast<std::ptrdiff_t>(item.last));
    lines.insert(lines.begin() + static_cast<std::ptrdiff_t>(item.first), added.begin(), added.end());
    return Write(page, Join(lines));
}

// 一个子程序放在中间和末尾各得到一页。start 是它的声明之后的那一行，end 是它的区域结束的地方，都从 0 数。
struct Case {
    std::string page;
    std::size_t start;
    std::size_t end;
    std::string head;  // 它的声明部分
    bool only_blank;
};

std::vector<Case> Cases() {
    std::vector<Case> cases;
    const std::string before = ".程序集 集\n\n.子程序 前\n\n' 前\n\n\n";
    for (const std::string& head : {std::string(".子程序 试\n"), std::string(".子程序 试\n.参数 甲, 整数型\n.局部变量 乙, 整数型\n")}) {
        for (const char* body : {"\n", "\n\n\n", "' 注\n", "甲 ＝ 1\n", "\n甲 ＝ 1\n\n\n乙 ＝ 1\n\n", ".如果真 (真)\n.如果真结束\n\n",
                                 "\n.如果 (真)\n\n.否则\n\n.如果结束\n\n\n"}) {
            for (const char* after : {"", "\n.子程序 后\n\n\n", "\n.子程序 后\n\n\n' 后\n"}) {
                const std::string page = before + head + "\n" + body + after;
                const std::size_t start = Split(before + head).size();
                const std::size_t end = start + 1 + Split(body).size() + (*after ? 1 : 0);
                cases.push_back({page, start, end, head, std::string(body).find_first_not_of('\n') == std::string::npos});
            }
        }
    }
    return cases;
}

void TestBlankRounds() {
    bool output = true;
    bool added = true;
    bool blanks_kept = true;
    bool restored = true;
    bool explicit_added = true;
    bool explicit_removed = true;
    for (const Case& each : Cases()) {
        const std::string& page = each.page;
        output = output && Output(page) == page && Write(page, page) == page;
        for (std::size_t row = each.start; row <= each.end; ++row) {
            // 在任何一行前面加一行再删掉，反复做，和原来完全一样。
            std::string now = page;
            for (int turn = 0; turn < 3; ++turn) {
                const std::string more = Write(now, Insert(now, row, {kTemp}));
                added = added && std::ranges::count(Split(more), kTemp) == 1 && Without(more, kTemp).size() == now.size();
                blanks_kept = blanks_kept && Blanks(more) == Blanks(now);
                now = Write(more, Without(more, kTemp));
            }
            restored = restored && now == page;
            // 同时加了空行，空行都算数。
            for (const Strings& lines : {Strings{kTemp, "", "' 二"}, Strings{kTemp, "", "", "' 二"}}) {
                const std::string more = Write(page, Insert(page, row, lines));
                explicit_added = explicit_added && Blanks(more) == Blanks(page) + static_cast<std::ptrdiff_t>(lines.size()) - 2 &&
                                 more.find(Join(lines)) != std::string::npos;
            }
            const std::string more = Write(page, Insert(page, row, {""}));
            explicit_added = explicit_added && Blanks(more) == Blanks(page) + 1;
            Strings lines = Split(page);
            if (row < each.end && lines[row].empty()) {
                lines.erase(lines.begin() + static_cast<std::ptrdiff_t>(row));
                const std::string less = Write(page, Join(lines));
                explicit_removed = explicit_removed && less == Output(Join(lines)) && Blanks(less) <= Blanks(page);
            }
        }
    }
    CHECK(output);
    CHECK(added);
    CHECK(blanks_kept);
    CHECK(restored);
    CHECK(explicit_added);
    CHECK(explicit_removed);
}

// 在分隔后面加局部变量，后面的空行不会被当成分隔。
void TestBlankVariables() {
    bool kept = true;
    for (const Case& each : Cases()) {
        const Strings lines = Split(each.page);
        for (std::size_t row = each.start; row <= each.end; ++row) {
            const std::string more = Write(each.page, Insert(each.page, row, {kVar}));
            kept = kept && Blanks(more) == Blanks(each.page) && Write(more, Without(more, kVar)) == each.page;
            if (row < lines.size() && !lines[row].empty()) {
                break;  // 再往后就在语句中间了，那里不能有变量
            }
        }
    }
    CHECK(kept);
}

// 分隔都在原处的文本，不管原来是什么样，写入以后都和它完全一样。整页写回和恢复靠这一条。
void TestBlankExact() {
    bool exact = true;
    const std::vector<Case> cases = Cases();
    for (const Case& from : cases) {
        for (const Case& to : cases) {
            exact = exact && Write(from.page, to.page) == to.page;
        }
    }
    CHECK(exact);
}

// edit_code_item 的几种写法混着用。
void TestBlankItems() {
    bool restored = true;
    bool kept = true;
    for (const Case& each : Cases()) {
        const std::string text = ReadItem(each.page, "试").text;
        CHECK(!each.only_blank || text == each.head + "\n");
        const std::size_t head = Split(each.head).size();
        Strings writes;
        for (std::size_t row = head; row <= Split(text).size(); ++row) {
            writes.push_back(Insert(text, row, {kTemp}));  // 按行插入
        }
        if (each.only_blank) {
            writes.push_back(code_text::AddGaps(each.head + kTemp));  // 整个替换，写了或者没写分隔
            writes.push_back(code_text::AddGaps(each.head + "\n" + kTemp + "\n"));
        }
        for (const std::string& write : writes) {
            const std::string more = WriteItem(each.page, "试", write);
            kept = kept && Blanks(more) == Blanks(each.page);
            restored = restored && WriteItem(more, "试", Without(ReadItem(more, "试").text, kTemp)) == each.page &&
                       WriteItem(more, "试", code_text::AddGaps(text)) == each.page;
            if (each.only_blank) {
                restored = restored && WriteItem(more, "试", code_text::AddGaps(each.head)) == each.page;
            }
        }
    }
    CHECK(kept);
    CHECK(restored);
}

void TestBlankRewrites() {
    const std::string next = "\n.子程序 后\n\n' 后\n";
    const std::string head = ".程序集 集\n\n.子程序 试\n\n";
    // 整段重写又省掉了分隔时，写的空行都算数。
    const std::string page = head + "甲\n乙\n" + next;
    CHECK(Write(page, ".程序集 集\n\n.子程序 试\n丙\n\n丁\n乙\n" + next) == head + "丙\n\n丁\n乙\n" + next);
    CHECK(Write(page, head + "丙\n\n丁\n" + next.substr(1)) == head + "丙\n\n丁\n" + next);
    CHECK(Write(page, ".程序集 集\n\n.子程序 试\n丙\n\n甲\n乙\n" + next.substr(1)) == head + "丙\n\n甲\n乙\n" + next);
    // 一次在两处插入，同一页其他子程序也一起改。
    CHECK(Write(page, ".程序集 集\n\n.子程序 试\n丙\n\n甲\n乙\n\n丁\n.子程序 后\n戊\n\n' 后\n") ==
          head + "丙\n甲\n乙\n丁\n\n.子程序 后\n\n戊\n' 后\n");
    // 出错时行号仍是写的那一份里的。
    project::PageChange change;
    CHECK(code_text::PlanChange(project::PageType::kCode, page, ".程序集 集\n\n.子程序 试\n丙\n\n甲\n乙\t\n" + next, change)
              .starts_with("第 7 行有制表符"));
    // 说明差异时先说语句，不说空行。
    const code_text::Difference difference = code_text::FirstDifference(".子程序 试\n丙\n\n甲\n乙\n", ".子程序 试\n\n丙\n甲\n丁\n");
    CHECK(difference.line_a == 5 && difference.line_b == 5);

    using code_text::AddGaps;
    CHECK(AddGaps("") == "" && AddGaps(".子程序 甲") == ".子程序 甲\n\n" && AddGaps(".子程序 甲\n\n") == ".子程序 甲\n\n");
    CHECK(AddGaps(".子程序 甲\r\n.参数 乙\r\n丙\r\n\r\n丁") == ".子程序 甲\r\n.参数 乙\r\n\n丙\r\n\r\n丁\n");
    CHECK(AddGaps(".版本 2\n\n.子程序 甲\n\n.局部变量 乙\n丙\n.子程序 丁\n") ==
          ".版本 2\n\n.子程序 甲\n\n.局部变量 乙\n\n丙\n.子程序 丁\n\n");
    CHECK(AddGaps(".DLL命令 甲\n.参数 乙\n") == ".DLL命令 甲\n.参数 乙\n");
}

// 写入后 IDE 得到的内容和要写的不一样时，报错要说清差在哪里。
void TestMismatchProblem() {
    const auto has = [](const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; };
    const std::string sub = ".子程序 甲\n\n.如果真 (乙)\n    丙\n";
    // IDE 在末尾补了结束语句。
    const std::string tail = MismatchProblem(sub, sub + ".如果真结束\n");
    CHECK(has(tail, "末尾之后") && has(tail, "自动补了“.如果真结束”") && has(tail, "第 5 行") && has(tail, "缺少结束语句"));
    CHECK(!has(tail, "第 0 行") && !has(tail, "（没有）"));
    // 补在下一个子程序前面。
    const std::string next = "\n.子程序 丁\n\n戊\n";
    const std::string middle = MismatchProblem(sub + next, sub + ".如果真结束\n" + next);
    CHECK(has(middle, "第 6 行之前") && has(middle, "自动补了“.如果真结束”") && has(middle, "缺少结束语句"));
    // 多出来的不是流程语句时，不猜原因。
    const std::string other = MismatchProblem(sub, sub + "己\n庚\n");
    CHECK(has(other, "自动补了“己”") && has(other, "一共补了 2 行") && !has(other, "缺少结束语句"));
    // 内容被改掉、被丢掉。
    const std::string changed = MismatchProblem(sub, ".子程序 甲\n\n.如果真 (乙)\n    辛\n");
    CHECK(has(changed, "第 4 行开始不同") && has(changed, "IDE 得到的是“    辛”") && !has(changed, "缺少结束语句"));
    // 流程不完整时，IDE 把开头那一行当成普通命令。
    const std::string dropped = MismatchProblem(sub, ".子程序 甲\n\n如果真 (乙)\n丙\n");
    CHECK(has(dropped, "第 3 行开始不同") && has(dropped, "IDE 得到的是“如果真 (乙)”") && has(dropped, "缺少结束语句"));
    CHECK(has(MismatchProblem(".子程序 甲\n\n    .判断开始 (乙)\n", ".子程序 甲\n\n判断 (乙)\n"), "缺少结束语句"));
    CHECK(!has(MismatchProblem(".子程序 甲\n\n.判断 (乙)\n", ".子程序 甲\n\n.判断开始 (乙)\n"), "缺少结束语句"));
    CHECK(has(MismatchProblem(sub, ".子程序 甲\n\n.如果真 (乙)\n"), "到这里就结束了"));
    // 只差空行。
    const std::string blank = MismatchProblem(sub, sub + "\n");
    CHECK(has(blank, "末尾之后") && !has(blank, "第 0 行"));
    // 空文本、全是空行，两边互换。
    for (const std::string& each : {std::string(), std::string("\n\n\n"), sub}) {
        for (const std::string& other_text : {std::string(), std::string("\n"), std::string(" \n\t\n"), sub + "\n\n"}) {
            const std::string text = MismatchProblem(each, other_text);
            CHECK(!text.empty() && !has(text, "第 0 行"));
        }
    }
}

// 哪些改动会动到子程序包。标志的写法：[ 是开始，] 是结束，x 是单独收缩的，- 是没有折叠的。
void TestFolds() {
    const auto touched = [](std::string_view text, int begin, int end) {
        std::vector<std::uint32_t> flags;
        for (const char c : text) {
            flags.push_back(c == '[' ? folds::kStart : c == ']' ? folds::kEnd : c == 'x' ? folds::kMask : 0);
        }
        const std::optional<folds::Pack> pack = folds::Touched(flags, begin, end);
        return pack ? std::to_string(pack->first) + (pack->open ? "~" : "-") + std::to_string(pack->last) : std::string();
    };
    CHECK(touched("xxx", 0, 3).empty());  // 都是单独收缩的
    CHECK(touched("xxx", 1, 1).empty());
    CHECK(touched("-[-]-", 0, 1).empty());  // 包外面的
    CHECK(touched("-[-]-", 4, 5).empty());
    CHECK(touched("-[-]-", 1, 1).empty());  // 在包的前后插入
    CHECK(touched("-[-]-", 4, 4).empty());
    CHECK(touched("-[-]", 4, 4).empty());
    for (int i = 1; i < 4; ++i) {
        CHECK(touched("-[-]-", i, i + 1) == "1-3");
    }
    CHECK(touched("-[-]-", 0, 5) == "1-3");
    CHECK(touched("-[-]-", 2, 2) == "1-3");
    CHECK(touched("-[-]-", 3, 3) == "1-3");
    CHECK(touched("[[]]-", 3, 3) == "0-3");  // 嵌套的，按最外层算
    CHECK(touched("[[]]-", 4, 5).empty());
    CHECK(touched("[x]x", 1, 2) == "0-2");  // 包里单独收缩的
    CHECK(touched("[x]x", 3, 4).empty());
    CHECK(touched("[][]", 2, 2).empty());  // 两个包之间
    CHECK(touched("[][]", 3, 3) == "2-3");
    CHECK(touched("--[", 3, 3) == "2~2");  // 没有结束的，加在页尾也会收进去
    CHECK(touched("--[", 2, 3) == "2~2");
    CHECK(touched("-[--", 4, 4) == "1~3");
    CHECK(touched("-[--", 1, 1).empty());
    CHECK(touched("-]-]", 0, 4).empty());  // 没有开始的，不算折叠
    CHECK(touched("-]-]", 4, 4).empty());
    CHECK(touched("", 0, 0).empty());
    CHECK(folds::Strays({folds::kEnd, folds::kStart, folds::kMask, folds::kEnd, folds::kEnd, folds::kMask, 0}) == (std::vector<int>{0, 4}));
    CHECK(folds::Strays({folds::kMask, 0, folds::kStart, folds::kStart, folds::kEnd, folds::kEnd}).empty());
}

}  // namespace

// 语句的文字里注释从哪里开始。
void TestRemarkBegin() {
    const auto check = [](const wchar_t* code, const wchar_t* remark) {
        return names::RemarkBegin(ToGbk(std::wstring(code) + remark)) == ToGbk(code).size();
    };
    CHECK(check(L"", L"' 只有注释"));
    CHECK(check(L"  ", L"'"));
    CHECK(check(L"数 ＝ 1  ", L"' 后面的“注释'"));
    CHECK(check(L"文 ＝ “单引号 ' 和 ‘ 都在文本里”  ", L"' 注释"));
    CHECK(check(L"文 ＝ \"半角引号里的 '\" ", L"‘ 全角的单引号"));
    CHECK(check(L"没有注释 (1)", L""));
    CHECK(check(L"", L""));
}

// 代码部分的全角空格换成半角的，文本和注释里的不动。
void TestNarrowSpaces() {
    const auto narrow = [](const wchar_t* text, const wchar_t* old = L"") {
        return code_text::NarrowSpaces(ToUtf8(old), ToUtf8(text));
    };
    const auto same = [&](const wchar_t* text) { return narrow(text) == ToUtf8(text); };
    CHECK(same(L"甲 ＝ “全角\u3000在文本里”") && same(L"调试输出 (1)  ' 注释\u3000里的") && same(L"' \u3000甲"));
    CHECK(narrow(L"调试输出 (甲)\u3000' 说明\u3000这里") == ToUtf8(L"调试输出 (甲)  ' 说明\u3000这里"));
    CHECK(narrow(L"甲\u3000＝\u3000\u3000“\u3000乙”\u3000") == ToUtf8(L"甲 ＝ “\u3000乙”"));
    CHECK(narrow(L"\u3000返回 (甲)\n") == ToUtf8(L"返回 (甲)\n"));
    CHECK(narrow(L".如果 (真)\n\u3000返回 ()\n\u3000.否则\n\n\u3000.如果结束") ==
          ToUtf8(L".如果 (真)\n    返回 ()\n.否则\n\n.如果结束"));
    // 引号不配对的行不动；原有的行不动；声明行的备注不动。
    CHECK(same(L"\u3000甲 ＝ “没有右引号\u3000"));
    CHECK(narrow(L"\u3000甲\n\u3000乙", L"\u3000甲") == ToUtf8(L"\u3000甲\n乙"));
    CHECK(narrow(L".局部变量 甲,\u3000整数型, , \"0\", 备注\u3000甲, 乙") == ToUtf8(L".局部变量 甲, 整数型, , \"0\", 备注\u3000甲, 乙"));
    CHECK(narrow(L"\u3000.' 如果真 (甲\u3000＝ 1)") == ToUtf8(L".' 如果真 (甲 ＝ 1)"));
    // 逗号前、括号内侧由全角空格换来的空格不留；本来写的半角空格和文本里的全角空格不动。
    CHECK(narrow(L"甲 (\u3000乙\u3000, 丙\u3000)") == ToUtf8(L"甲 (乙, 丙)"));
    CHECK(narrow(L"甲 (\u3000“\u3000,\u3000”\u3000\u3000，\u3000丙)") == ToUtf8(L"甲 (“\u3000,\u3000”， 丙)"));
    CHECK(narrow(L"甲\u3000( 乙 , 丙 )") == ToUtf8(L"甲 ( 乙 , 丙 )"));
    CHECK(narrow(L"甲 (\u3000)  ' (\u3000)") == ToUtf8(L"甲 ()  ' (\u3000)"));
    CHECK(code_text::IsBlockStatement(ToUtf8(L".' 如果真 (甲)")) && !code_text::IsBlockStatement(ToUtf8(L".调试输出 (甲)")));
}

// 新写的“.' ”行只能是流程语句，原来就有的不管。
void TestMaskedStatement() {
    const std::string head = ToUtf8(L".版本 2\n.程序集 甲\n\n.子程序 乙\n\n");
    const auto plan = [&](const wchar_t* old, const wchar_t* text) {
        project::PageChange change;
        return code_text::PlanChange(project::PageType::kCode, head + ToUtf8(old), head + ToUtf8(text), change);
    };
    const std::string problem = plan(L"返回 ()\n", L".' 调试输出 (临时文本)\n返回 ()\n");
    CHECK(problem.find(ToUtf8(L"“.' 调试输出 (临时文本)”")) != std::string::npos &&
          problem.find(ToUtf8(L"写成“' 调试输出 (临时文本)”")) != std::string::npos);
    CHECK(plan(L"返回 ()\n", L".' 计次循环首 (2, )\n.' 计次循环尾 ()\n返回 ()\n").empty());
    // 屏蔽的流程语句用了全角括号：说明要用半角的。
    for (const wchar_t* line : {L".' 如果真（真）", L".' 如果真 （真）", L".' 如果（真）", L".' 计次循环首（2, ）"}) {
        const std::wstring text = std::wstring(line) + L"\n返回 ()\n";
        CHECK(plan(L"返回 ()\n", text.c_str()).find(ToUtf8(L"要用半角括号")) != std::string::npos);
    }
    // 参数的文本和注释里有全角括号没有关系。
    for (const wchar_t* line : {L".' 如果真 (甲 ＝ “（”)", L".' 如果真 (真)  ' 说明（一）", L".' 如果真(取（甲）)"}) {
        const std::wstring text = std::wstring(line) + L"\n.如果真结束\n返回 ()\n";
        CHECK(plan(L"返回 ()\n", text.c_str()).empty());
    }
    CHECK(plan(L"返回 ()\n", L".' 认不出的（）\n返回 ()\n").find(ToUtf8(L"不能这样屏蔽")) != std::string::npos);
    // 没屏蔽的全角括号 IDE 认得，空行要和半角的一样安排。
    {
        project::PageChange half, full;
        const auto text = [&](const wchar_t* body) { return head + ToUtf8(body); };
        CHECK(code_text::PlanChange(project::PageType::kCode, text(L"返回 ()\n"),
                                    text(L".如果 (真)\n.否则\n.如果结束\n返回 ()\n"), half).empty());
        CHECK(code_text::PlanChange(project::PageType::kCode, text(L"返回 ()\n"),
                                    text(L".如果（真)\n.否则\n.如果结束\n返回 ()\n"), full).empty());
        CHECK(!half.blocks.subs.empty() && full.blocks.subs.size() == half.blocks.subs.size() &&
              full.blocks.subs[0].lines.size() == half.blocks.subs[0].lines.size());
    }
    CHECK(plan(L".' 认不出的 ()\n", L".' 认不出的 ()\n返回 ()\n").empty());
    // “否则”“默认”和三种结束行不能屏蔽，报错里要有正确的写法。
    for (const wchar_t* word : {L"否则", L"默认", L"如果结束", L"如果真结束", L"判断结束"}) {
        const std::wstring text = L".' 如果真 (真)\n.' " + std::wstring(word) + L"\n返回 ()\n";
        const std::string wrong = plan(L"返回 ()\n", text.c_str());
        CHECK(wrong.starts_with(ToUtf8(L"第 7 行的“.' " + std::wstring(word) + L"”要写成“." + word + L"”")));
    }
    CHECK(plan(L"返回 ()\n", L".' 如果真 (真)\n    ' 返回 ()\n.如果真结束\n返回 ()\n").empty());
}

// 长行只留命中处附近，按字切。
void TestExcerpt() {
    std::wstring wide;
    for (int i = 0; i < 30000; ++i) {
        wide += L'汉';
    }
    wide[20000] = L'X';
    const std::string line = ToUtf8(wide);
    const std::string part = code_text::Excerpt(line, 20000);
    CHECK(part == ToUtf8(L"…" + wide.substr(19940, 200) + L"…"));
    CHECK(code_text::Excerpt(line, 0) == ToUtf8(wide.substr(0, 200) + L"…"));
    CHECK(code_text::Excerpt(line, 29999) == ToUtf8(L"…" + wide.substr(29800)));
    CHECK(code_text::Excerpt("abc", 2) == "abc");
}

// 固定文本按行查找：列号按字数；一行里命中很多次也要和长度成正比。
void TestFindInLines() {
    const std::string han = ToUtf8(L"汉");
    std::map<int, int> columns;
    const auto hits = code_text::FindInLines("xx\n\n" + han + "bab\nab", {"b", "ab", "zz"}, &columns);
    CHECK((hits == std::map<int, std::vector<int>>{{3, {0, 1}}, {4, {0, 1}}}));
    CHECK((columns == std::map<int, int>{{3, 1}, {4, 0}}));
    CHECK(code_text::FindInLines("aaa", {"a"}).size() == 1);

    std::string line;
    for (int i = 0; i < 800000; ++i) {
        line += "ab";
    }
    const std::string text = line + "\n" + line;
    const ULONGLONG begin = GetTickCount64();
    columns.clear();
    const auto found = code_text::FindInLines(text, {"b", "a", "ab"}, &columns);
    CHECK(GetTickCount64() - begin < 2000);
    CHECK((found == std::map<int, std::vector<int>>{{1, {0, 1, 2}}, {2, {0, 1, 2}}}));
    CHECK((columns == std::map<int, int>{{1, 0}, {2, 0}}));
}

// 代码的结构：配对，每个分支至少有一条语句。
void TestSoundCode() {
    const auto sound = [](std::string_view marks) { return code_text::IsSoundCode(marks); };
    CHECK(sound("\x6A") && !sound(""));
    CHECK(sound("\x6B\x6A\x50\x6A\x51\x72\x6A"));
    CHECK(!sound("\x6B\x50\x6A\x51\x72\x6A") && !sound("\x6B\x6A\x50\x51\x72\x6A"));  // 1.5.4 写入后崩溃的样子
    CHECK(sound("\x6D\x6E\x6A\x53\x6E\x6A\x53\x6F\x6A\x54\x74"));
    CHECK(!sound("\x6D\x6E\x53\x6E\x6A\x53\x6F\x6A\x54\x74") && !sound("\x6D\x6E\x6A\x53\x6F\x54\x74") &&
          !sound("\x6D\x6E\x6A\x54\x74") && !sound("\x6E\x6A\x53\x6F\x6A\x54\x74"));
    CHECK(sound("\x6C\x52\x73\x6A") && sound("\x70\x55\x71"));  // 空的“如果真”和循环可以没有语句
    CHECK(sound("\x70\x6B\x6C\x52\x73\x6A\x50\x6A\x51\x72\x55\x71"));
    // 多余、缺少、错位的标记。
    for (const std::string_view bad : {"\x6A\x51\x72", "\x72", "\x6B\x6A\x50\x6A", "\x6C\x6A", "\x70\x6C\x55\x71\x52\x73",
                                       "\x6C\x52\x72", "\x6C\x55\x71", "\x6D\x6A", "\x6A\x40", "\x6B\x6A\x51\x72"}) {
        CHECK(!sound(bad));
    }
}

// “.程序集”行的解析、格式化和改动规划。
void TestAssemblyHead() {
    using code_text::AssemblyHead;
    using code_text::FormatAssemblyHead;
    using code_text::ParseAssemblyHead;

    AssemblyHead head;
    CHECK(ParseAssemblyHead(".程序集 集1", head).empty() && head.name == "集1" && head.base.empty() && !head.is_public &&
          head.remark.empty());
    CHECK(ParseAssemblyHead(".程序集 类1, 基类1, 公开, 备注, 带逗号(1)", head).empty() && head.name == "类1" &&
          head.base == "基类1" && head.is_public && head.remark == "备注, 带逗号(1)");
    CHECK(ParseAssemblyHead(".程序集 类1, , 公开, 备注", head).empty() && head.base.empty() && head.is_public &&
          head.remark == "备注");
    CHECK(ParseAssemblyHead(".程序集 集1, , , ", head).empty() && head.base.empty() && !head.is_public && head.remark.empty());
    CHECK(!ParseAssemblyHead(".程序集 类1, 基类1, 私有", head).empty());
    CHECK(!ParseAssemblyHead(".程序集 类1, 基类1, , \t", head).empty());
    CHECK(!ParseAssemblyHead(std::string(".程序集 类1, 基类1, , \x01"), head).empty());
    CHECK(!ParseAssemblyHead(std::string(".程序集 类1, 基类1, , \x7F"), head).empty());
    CHECK(!ParseAssemblyHead(".子程序 子1", head).empty());
    CHECK(!ParseAssemblyHead(".程序集 类1, 基类1, , 😀", head).empty());
    // 非严格模式允许解析工程里已有的制表符/控制字符，不拦住后续修改或清理。
    CHECK(ParseAssemblyHead(".程序集 类1, 基类1, , \t旧注", head, 1, false).empty() && head.base == "基类1" &&
          head.remark == "\t旧注");

    CHECK(FormatAssemblyHead("集1", "", false, "") == ".程序集 集1");
    CHECK(FormatAssemblyHead("类1", "基1", false, "") == ".程序集 类1, 基1");
    CHECK(FormatAssemblyHead("类1", "", true, "") == ".程序集 类1, , 公开");
    CHECK(FormatAssemblyHead("类1", "基1", true, "") == ".程序集 类1, 基1, 公开");
    CHECK(FormatAssemblyHead("集1", "", false, "注") == ".程序集 集1, , , 注");
    CHECK(FormatAssemblyHead("类1", "基1", false, "注") == ".程序集 类1, 基1, , 注");
    CHECK(FormatAssemblyHead("类1", "", true, "注") == ".程序集 类1, , 公开, 注");
    CHECK(FormatAssemblyHead("类1", "基1", true, "注, 含逗号") == ".程序集 类1, 基1, 公开, 注, 含逗号");
    CHECK(FormatAssemblyHead(ToGbk(L"类1"), ToGbk(L"基1"), true, ToGbk(L"注"), true) == ToGbk(L".程序集 类1, 基1, 公开, 注"));

    // 备注带括号时逗号旁空格仍正常归一化（UTF-8 和 GBK 两种编码）。
    CHECK(code_text::SameCode(".程序集 类1, 基1, , 备注(1)\n", ".程序集 类1,基1,,备注(1)\n"));
    CHECK(code_text::SameCode(ToGbk(L".程序集 类1, 基1, , 备注(1)\n"), ToGbk(L".程序集 类1,基1,,备注(1)\n")));
    // NarrowSpaces：声明里的全角空格换半角，备注里的不动。
    CHECK(code_text::NarrowSpaces(".程序集 类1\n", ".程序集 类1,　基1,　公开, 注　释\n") == ".程序集 类1, 基1, 公开, 注　释\n");

    // PlanChange：基类、公开、备注分别和组合改动，以及名称改动被拒绝。
    {
        project::PageChange change;
        CHECK(code_text::PlanChange(project::PageType::kCode, ".程序集 类1\n", ".程序集 类1, 基1, 公开, 说明\n", change).empty());
        CHECK(!change.empty() && change.vars.empty() && change.blocks.empty());
        CHECK(change.head.change_base && change.head.base == ToGbk(L"基1"));
        CHECK(change.head.change_public && change.head.is_public);
        CHECK(change.head.change_remark && change.head.remark == ToGbk(L"说明"));
    }
    {
        project::PageChange change;
        CHECK(code_text::PlanChange(project::PageType::kCode, ".程序集 类1, 基1, 公开, 旧\n", ".程序集 类1\n", change).empty());
        CHECK(change.head.change_base && change.head.base.empty());
        CHECK(change.head.change_public && !change.head.is_public);
        CHECK(change.head.change_remark && change.head.remark.empty());
    }
    {
        // 只加了末尾空逗号或基类仅英文大小写不同，不算改动。
        project::PageChange change;
        CHECK(code_text::PlanChange(project::PageType::kCode, ".程序集 类1, BaseA\n", ".程序集 类1, basea, , \n", change).empty());
        CHECK(change.empty());
    }
    {
        // 原来备注里带制表符时，允许改基类或清掉制表符。
        project::PageChange change;
        CHECK(code_text::PlanChange(project::PageType::kCode, ".程序集 类1, , , \t旧注\n", ".程序集 类1, 基1, , 新注\n", change).empty());
        CHECK(change.head.change_base && change.head.base == ToGbk(L"基1"));
        CHECK(change.head.change_remark && change.head.remark == ToGbk(L"新注"));
    }
    {
        // 名称改动必须走改名工具。
        project::PageChange change;
        const std::string err = code_text::PlanChange(project::PageType::kCode, ".程序集 类1\n", ".程序集 类2\n", change);
        CHECK(err.find("程序集") != std::string::npos && err.find("rename_item") != std::string::npos);
    }
    {
        // 公开格写错字被拒。
        project::PageChange change;
        const std::string err = code_text::PlanChange(project::PageType::kCode, ".程序集 类1\n", ".程序集 类1, , 错字\n", change);
        CHECK(err.find("公开") != std::string::npos);
    }
}

int main() {
    TestAssemblyHead();
    TestSoundCode();
    TestMismatchProblem();
    TestFindInLines();
    TestRemarkBegin();
    TestNarrowSpaces();
    TestExcerpt();
    TestMaskedStatement();
    const TestData data;
    const auto show = [](const std::string& text) { return code_text::ShowMaskedSwitch(text); };
    CHECK(show(".判断开始断 (甲 ＝ 1)") == ".' 判断开始 (甲 ＝ 1)");
    // 缩进、行数和换行符不变；屏蔽开头后面的分支原样。
    CHECK(show(".子程序 甲\r\n\r\n    .判断开始断 (甲)\r\n        ' 乙\r\n    .判断 (丙)\r\n\r\n") ==
          ".子程序 甲\r\n\r\n    .' 判断开始 (甲)\r\n        ' 乙\r\n    .判断 (丙)\r\n\r\n");
    // 注释、文本常量和名称里的同样文字不动。
    for (const std::string& kept :
         {std::string("' .判断开始断 (甲)"), std::string("    甲 ＝ “.判断开始断 (乙)”"),
          std::string("调试输出 (甲)  ' .判断开始断 (乙)"), std::string(".判断开始断开 ()"), std::string(".判断开始 (甲)"),
          std::string(".' 判断开始 (甲)"), std::string()}) {
        CHECK(show(kept) == kept);
    }
    // IDE 里的原始字节是 GBK。
    CHECK(show(ToGbk(L"    .判断开始断 (甲)\r\n")) == ToGbk(L"    .' 判断开始 (甲)\r\n"));
    // 换过的写法和原来的算同一段代码，也能认出是屏蔽的语句。
    CHECK(code_text::SameCode(".判断开始断 (甲)", show(".判断开始断 (甲)")));
    CHECK(code_text::Unmask(show(".判断开始断 (甲)")) == ".判断开始 (甲)");
    // 子程序里的空行是内容，分隔用的和 IDE 一定要有的不算。
    const std::string sub = ".子程序 甲\n\n乙\n";
    CHECK(!code_text::SameCode(sub, sub + "\n"));
    CHECK(!code_text::SameCode(sub, ".子程序 甲\n\n\n乙\n"));
    CHECK(code_text::SameCode(sub, ".子程序 甲\n乙\n"));
    CHECK(code_text::SameCode(sub + ".如果真 (丙)\n.如果真结束\n", sub + ".如果真 (丙)\n.如果真结束\n\n"));
    TestBlankRounds();
    TestBlankVariables();
    TestBlankExact();
    TestBlankItems();
    TestBlankRewrites();
    TestFolds();
    return Failures();
}
