#include "ide/code_text.h"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <iterator>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "ide/gbk.h"
#include "ide/rename.h"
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

// rest 是一行里关键字后面的部分：这个关键字是不是到这里为止。IDE 也认紧跟着的全角左括号。
bool EndsWord(std::string_view rest) {
    return rest.empty() || rest.front() == ' ' || rest.front() == '(' || rest.starts_with("\xEF\xBC\x88") ||
           rest.starts_with("\xA3\xA8");  // UTF-8 和 GBK 的全角左括号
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

// 这一行是不是“.程序集”声明（UTF-8 或 GBK）。备注里可能有括号，仍要按声明行归一化逗号旁的空格。
bool IsAssemblyHeadLine(std::string_view line) {
    static const std::string kAssemblyGbk = ToGbk(L".程序集");
    return IsDeclaration(line, kAssembly) || IsDeclaration(line, kAssemblyGbk);
}

// 去掉 IDE 会重新排版的部分。空行得到空串。
std::string Normalize(std::string_view line) {
    if (line.ends_with('\r')) {
        line.remove_suffix(1);
    }
    line = Trim(line);
    if (!line.starts_with('.') || (!IsAssemblyHeadLine(line) && line.find('(') != std::string_view::npos)) {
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

// ---------------------------------------------------------------- 子程序的语句行

// 会影响空行的几种行。被屏蔽的和没屏蔽的一样。
enum class Word { kOther, kSub, kVar, kIf, kElse, kEndIf, kEndIfTrue, kSwitch, kCase, kDefault, kEndSwitch, kEndLoop };

Word WordOf(std::string_view line) {
    struct Keyword {
        std::string utf8;
        std::string gbk;
        Word word;
    };
    static const std::vector<Keyword> kKeywords = [] {
        std::vector<Keyword> keywords;
        for (const auto& [text, word] : std::initializer_list<std::pair<const wchar_t*, Word>>{
                 {L".子程序", Word::kSub},           {L".参数", Word::kVar},             {L".局部变量", Word::kVar},
                 {L".如果", Word::kIf},              {L".否则", Word::kElse},            {L".如果结束", Word::kEndIf},
                 {L".如果真结束", Word::kEndIfTrue}, {L".判断开始", Word::kSwitch},      {L".判断", Word::kCase},
                 {L".默认", Word::kDefault},         {L".判断结束", Word::kEndSwitch},   {L".判断循环尾", Word::kEndLoop},
                 {L".循环判断尾", Word::kEndLoop},   {L".计次循环尾", Word::kEndLoop},   {L".变量循环尾", Word::kEndLoop}}) {
            keywords.push_back({ToUtf8(text), ToGbk(text), word});
        }
        return keywords;
    }();
    if (!line.starts_with('.')) {
        return Word::kOther;
    }
    const std::string unmasked = Unmask(line);
    const std::string_view plain = unmasked.empty() ? line : std::string_view(unmasked);
    for (const Keyword& keyword : kKeywords) {
        for (const std::string& name : {std::cref(keyword.utf8), std::cref(keyword.gbk)}) {
            if (plain.starts_with(name) && EndsWord(plain.substr(name.size()))) {
                return keyword.word;
            }
        }
    }
    return Word::kOther;
}

// 一个子程序的行，换行符和缩进已经去掉。
struct Sub {
    std::vector<BodyLine> head;  // 声明、参数和局部变量
    std::vector<BodyLine> body;  // 语句，空行也是一行
};

// 整页的行。没有子程序的页，全部在 before 里。
struct Page {
    std::vector<BodyLine> before;  // 第一个子程序之前的，不含空行
    std::vector<Sub> subs;
};

// 开头的声明、参数和局部变量有几行，连同夹在里面的空行。
std::size_t HeadSize(const std::vector<BodyLine>& lines) {
    std::size_t end = 1;
    for (std::size_t i = 1; i < lines.size() && (lines[i].text.empty() || WordOf(lines[i].text) == Word::kVar); ++i) {
        if (!lines[i].text.empty()) {
            end = i + 1;
        }
    }
    return end;
}

// 从“.子程序”那一行开始的全部行分成两部分。IDE 在变量和语句之间、子程序和子程序之间各输出一个空行，
// 这两个只是分隔；其余的空行都是语句。last 表示后面没有别的子程序了，这时没有末尾的分隔。
Sub SplitSub(std::vector<BodyLine> lines, bool last) {
    if (!last && lines.size() > 1 && lines.back().text.empty()) {
        lines.pop_back();
    }
    std::size_t end = HeadSize(lines);
    Sub sub;
    for (std::size_t i = 0; i < end; ++i) {
        if (!lines[i].text.empty()) {  // 变量之间的空行 IDE 不会输出，不算内容
            sub.head.push_back(std::move(lines[i]));
        }
    }
    if (end < lines.size() && lines[end].text.empty()) {
        ++end;
    }
    sub.body.assign(std::make_move_iterator(lines.begin() + static_cast<std::ptrdiff_t>(end)),
                    std::make_move_iterator(lines.end()));
    return sub;
}

Page ParsePage(std::string_view text) {
    Page page;
    std::vector<BodyLine> sub;
    int number = 0;
    for (const std::string_view line : Lines(text)) {
        BodyLine current{Normalize(line), ++number};
        if (WordOf(current.text) == Word::kSub) {
            if (!sub.empty()) {
                page.subs.push_back(SplitSub(std::move(sub), false));
            }
            sub = {std::move(current)};
        } else if (!sub.empty()) {
            sub.push_back(std::move(current));
        } else if (!current.text.empty()) {
            page.before.push_back(std::move(current));
        }
    }
    if (!sub.empty()) {
        page.subs.push_back(SplitSub(std::move(sub), true));
    }
    return page;
}

// IDE 是不是一定要在这两行之间有一条语句，哪怕是空行。next 为空表示后面没有了。
// 依据是解析器 0x4D78F0 的末尾一段。
bool NeedsBlank(const std::string* previous, const std::string* next) {
    if (!previous) {
        return !next;  // 一条语句都没有的子程序
    }
    const Word after = next ? WordOf(*next) : Word::kOther;
    switch (WordOf(*previous)) {
        case Word::kIf: return after == Word::kElse;
        case Word::kElse: return after == Word::kEndIf;
        case Word::kSwitch:
        case Word::kCase: return after == Word::kCase || after == Word::kDefault;
        case Word::kDefault: return after == Word::kEndSwitch;
        case Word::kEndIf:
        case Word::kEndIfTrue:
        case Word::kEndSwitch:
            return !next || after == Word::kElse || after == Word::kEndIf || after == Word::kEndIfTrue ||
                   after == Word::kCase || after == Word::kDefault || after == Word::kEndSwitch || after == Word::kEndLoop;
        default: return false;
    }
}

// 子程序的语句行，补上 IDE 一定要有的空行。
std::vector<BodyLine> CompleteBody(const Sub& sub) {
    const std::vector<BodyLine>& body = sub.body;
    std::vector<BodyLine> result;
    for (std::size_t i = 0; i <= body.size(); ++i) {
        if (NeedsBlank(i > 0 ? &body[i - 1].text : nullptr, i < body.size() ? &body[i].text : nullptr)) {
            result.push_back({{}, i > 0 ? body[i - 1].line : sub.head.back().line});
        }
        if (i < body.size()) {
            result.push_back(body[i]);
        }
    }
    return result;
}

// 整页要比较的行，依次排开。
std::vector<BodyLine> Flatten(Page page) {
    std::vector<BodyLine> lines = std::move(page.before);
    for (Sub& sub : page.subs) {
        std::vector<BodyLine> body = CompleteBody(sub);
        std::ranges::move(sub.head, std::back_inserter(lines));
        std::ranges::move(body, std::back_inserter(lines));
    }
    return lines;
}

// ---------------------------------------------------------------- 切分声明块

struct Line {
    std::string_view text;
    int number;  // 在整段文本里的行号
};

struct Block {
    std::vector<Line> lines;        // 子程序包括它和下一个子程序之间的空行
    std::vector<BodyLine> content;  // 不是子程序的声明：去掉排版差异和空行后的内容
    Sub sub;                        // 子程序的内容
};

struct Declarations {
    std::string_view head;  // “.程序集”那一行，只有代码页有
    int head_line = 0;
    std::vector<Block> vars;  // 程序集变量，每个一行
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

// 去掉了排版差异的全部行，空行是空串。
std::vector<BodyLine> Rows(const Block& block) {
    std::vector<BodyLine> rows;
    for (const Line& line : block.lines) {
        rows.push_back({Normalize(line.text), line.number});
    }
    return rows;
}

std::string Split(project::PageType type, std::string_view text, Declarations& page) {
    const std::string_view keyword = KeywordOf(type);
    const bool is_code = type == project::PageType::kCode;
    int number = 0;
    for (const std::string_view line : Lines(text)) {
        ++number;
        if (IsDeclaration(line, ".支持库")) {
            return At(number) + "是“.支持库”。写入页面不能增减支持库，请去掉这一行";
        }
        if (IsDeclaration(line, keyword)) {
            page.blocks.push_back({{{line, number}}});
        } else if (!page.blocks.empty()) {
            page.blocks.back().lines.push_back({line, number});
        } else if (is_code && page.head.empty() && IsDeclaration(line, kAssembly)) {
            page.head = line;
            page.head_line = number;
        } else if (is_code && !page.head.empty() && IsDeclaration(line, kAssemblyVar)) {
            page.vars.push_back({{{line, number}}});
        } else if (!Trim(line).empty() && !(page.head.empty() && IsDeclaration(line, ".版本"))) {
            return At(number) + "不属于任何声明。" +
                   (is_code ? "代码页要以“.程序集”开头，接着是程序集变量，再是子程序"
                            : "这一页只能有“" + std::string(keyword) + "”");
        }
    }
    if (is_code && page.head.empty()) {
        return "缺少“.程序集”行，请保留它原来的内容";
    }
    for (std::vector<Block>* blocks : {&page.vars, &page.blocks}) {
        for (Block& block : *blocks) {
            std::vector<BodyLine> lines = Rows(block);
            if (is_code && blocks == &page.blocks) {
                block.sub = SplitSub(std::move(lines), &block == &blocks->back());
            } else {
                std::erase_if(lines, [](const BodyLine& each) { return each.text.empty(); });
                block.content = std::move(lines);
            }
        }
    }
    return {};
}

// ---------------------------------------------------------------- 找出改动

bool SameText(const std::vector<BodyLine>& a, const std::vector<BodyLine>& b) {
    return std::ranges::equal(a, b, {}, &BodyLine::text, &BodyLine::text);
}

// 去掉两头相同的部分。whole_item 表示不能只插入，至少要连带换掉相邻的一项。
void Compare(const std::vector<Block>& before, const std::vector<Block>& after, bool whole_item,
             project::BlockChange& change) {
    const auto same = [](const Block& a, const Block& b) {
        return SameText(a.content, b.content) && SameText(a.sub.head, b.sub.head) && SameText(a.sub.body, b.sub.body);
    };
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

// 按先后顺序配对两列文字，尽量多配上。返回 b 的每一项对应 a 的第几项，没有对应的是 -1。
std::vector<int> Match(const std::vector<std::string_view>& a, const std::vector<std::string_view>& b) {
    std::vector<int> result(b.size(), -1);
    std::size_t first = 0;
    std::size_t a_end = a.size();
    std::size_t b_end = b.size();
    while (first < a_end && first < b_end && a[first] == b[first]) {
        result[first] = static_cast<int>(first);
        ++first;
    }
    while (a_end > first && b_end > first && a[a_end - 1] == b[b_end - 1]) {
        result[--b_end] = static_cast<int>(--a_end);
    }
    const std::size_t rows = a_end - first;
    const std::size_t columns = b_end - first;
    constexpr std::size_t kLimit = 1'000'000;  // 再多就不找最好的配法了，配不上的只是当成新写的
    if (rows == 0 || columns == 0 || rows * columns > kLimit) {
        return result;
    }
    // length(i, j) 是 a 从 i 起、b 从 j 起的最长公共子序列的长度。
    std::vector<std::uint16_t> table((rows + 1) * (columns + 1));
    const auto length = [&](std::size_t i, std::size_t j) -> std::uint16_t& { return table[i * (columns + 1) + j]; };
    for (std::size_t i = rows; i-- > 0;) {
        for (std::size_t j = columns; j-- > 0;) {
            length(i, j) = a[first + i] == b[first + j] ? static_cast<std::uint16_t>(length(i + 1, j + 1) + 1)
                                                        : std::max(length(i + 1, j), length(i, j + 1));
        }
    }
    for (std::size_t i = 0, j = 0; i < rows && j < columns;) {
        if (a[first + i] == b[first + j]) {
            result[first + j++] = static_cast<int>(first + i++);
        } else if (length(i + 1, j) >= length(i, j + 1)) {
            ++i;
        } else {
            ++j;
        }
    }
    return result;
}

// 声明行里的名称。
std::string_view NameOf(std::string_view line) {
    const std::string_view rest = line.substr(std::min(line.find(' '), line.size()));
    return Trim(rest.substr(0, rest.find(',')));
}

std::vector<std::string_view> Texts(const std::vector<BodyLine>& lines) {
    std::vector<std::string_view> texts;
    for (const BodyLine& line : lines) {
        texts.push_back(line.text);
    }
    return texts;
}

using Moves = std::vector<std::pair<int, int>>;  // 第 first 行的空行挪到第 second 行后面

std::vector<Line> Moved(const std::vector<Line>& lines, const Moves& moves) {
    std::vector<Line> result;
    for (const Line& line : lines) {
        if (std::ranges::find(moves, line.number, &Moves::value_type::first) == moves.end()) {
            result.push_back(line);
        }
        for (const auto& [from, to] : moves) {
            if (to == line.number) {
                result.push_back({{}, from});
            }
        }
    }
    return result;
}

// 找出一个子程序里不在原处的分隔。
//
// 分隔不是语句，IDE 输出文本时总在声明后面和子程序后面各写一个。新的行要是插在第一个前面，或者第二个后面，
// 原来的分隔就夹到了语句里。把它当成语句，IDE 又会另写一个，于是每插入一次就多出一个空行。新变量插在第一个
// 后面时则相反，后面的空行会被当成分隔，少掉一个。
// 所以，原来的分隔还在、旁边原来的那一行也还在时，把它挪回该在的地方，空行的总数就和写的一样。
// 分隔都在该在的地方时什么都不用挪，IDE 输出的文本都是这样，因此整页写回和恢复不受影响。
void FindMoves(const Block& before, bool before_last, const Block& after, bool after_last, Moves& moves) {
    const std::vector<BodyLine> a = Rows(before);
    const std::vector<BodyLine> b = Rows(after);
    const auto blank = [](const std::vector<BodyLine>& rows, std::size_t i) { return i < rows.size() && rows[i].text.empty(); };
    const std::size_t a_gap = HeadSize(a);  // 声明后面的分隔
    const std::size_t a_tail = a.size() - 1;  // 子程序后面的分隔
    const std::size_t head = HeadSize(b);
    const bool has_gap = blank(b, head);
    const bool has_tail = after_last || b.back().text.empty();
    const bool inside = std::ranges::any_of(b.begin(), b.begin() + static_cast<std::ptrdiff_t>(head),
                                            [](const BodyLine& row) { return row.text.empty(); });
    if ((has_gap && has_tail && !inside) || !blank(a, a_gap)) {
        return;
    }

    const std::vector<int> matched = Match(Texts(a), Texts(b));
    const auto is = [&](std::size_t row, std::size_t old) {  // 新的第 row 行就是原来的第 old 行，两个都到了末尾也算
        return row < b.size() ? matched[row] == static_cast<int>(old) : old >= a.size();
    };
    const auto place = [&](std::size_t old) {  // 原来的第 old 行现在是第几行，没有了就是 0
        const auto found = std::ranges::find(matched, static_cast<int>(old));
        return found == matched.end() ? std::size_t{0} : static_cast<std::size_t>(found - matched.begin());
    };
    const std::size_t gap = place(a_gap);
    const std::size_t tail = !before_last && a_tail > a_gap && blank(a, a_tail) ? place(a_tail) : 0;
    const int head_end = b[head - 1].line;

    // 变量插在分隔和空行后面：它们都挪到变量后面。已经另外写了一个分隔时，原来的分隔就不用了。
    const bool own_gap = has_gap && matched[head] < 0;
    std::size_t last = 0;
    for (std::size_t i = 1; i < head; ++i) {
        last = b[i].text.empty() && matched[i] >= 0 ? static_cast<std::size_t>(matched[i]) : last;
    }
    if (last > 0 && is(own_gap ? head + 1 : head, last + 1)) {
        for (std::size_t i = 1; i < head; ++i) {
            if (b[i].text.empty() && matched[i] >= 0 && !(own_gap && i == gap)) {
                moves.emplace_back(b[i].line, head_end);
            }
        }
    }
    // 语句插在第一个分隔前面，或者第二个后面。两个分隔要都还在，否则是整段重写时省掉了分隔，空行都要算数。
    const bool kept = gap > 0 && (before_last || after_last || tail > 0);
    if (!has_gap && kept && gap > head && is(gap + 1, a_gap + 1)) {
        moves.emplace_back(b[gap].line, head_end);
    }
    if (!has_tail && kept && tail > head && is(tail - 1, a_tail - 1)) {
        moves.emplace_back(b[tail].line, b.back().line);
    }
}

// 把挪了位置的分隔都放回去。before 是修改前的声明，按名称对上。
Moves RestoreGaps(const std::vector<Block>& before, std::vector<Block>& after) {
    const auto names = [](const std::vector<Block>& blocks) {
        std::vector<std::string_view> result;
        for (const Block& block : blocks) {
            result.push_back(NameOf(block.sub.head.front().text));
        }
        return result;
    };
    const std::vector<int> matched = Match(names(before), names(after));
    Moves all;
    for (std::size_t i = 0; i < after.size(); ++i) {
        if (matched[i] < 0) {
            continue;
        }
        const Block& old = before[static_cast<std::size_t>(matched[i])];
        const bool old_last = &old == &before.back();
        const bool last = i + 1 == after.size();
        if (old_last == last && std::ranges::equal(old.lines, after[i].lines, {}, &Line::text, &Line::text)) {
            continue;
        }
        Moves moves;
        FindMoves(old, old_last, after[i], last, moves);
        if (!moves.empty()) {
            after[i].lines = Moved(after[i].lines, moves);
            after[i].sub = SplitSub(Rows(after[i]), last);
            std::ranges::move(moves, std::back_inserter(all));
        }
    }
    return all;
}

// 逐行对照一个子程序的语句，相同的沿用原来的。
void PlanLines(const Sub& before, const Sub& after, project::SubChange& change) {
    // 新加的参数或局部变量可能和别处的变量、常量同名，提到这个名称的语句意思就变了，要重新认一遍。
    std::vector<std::string_view> added;
    if (!change.in_place) {
        for (const BodyLine& line : after.head) {
            const std::string_view name = NameOf(line.text);
            if (&line != &after.head.front() && !name.empty() &&
                std::ranges::none_of(before.head, [&](const BodyLine& old) { return NameOf(old.text) == name; })) {
                added.push_back(name);
            }
        }
    }
    const auto reusable = [&](const std::string& text) {
        return std::ranges::none_of(added, [&](std::string_view name) { return text.find(name) != std::string::npos; });
    };

    std::unordered_map<std::string_view, int> places;  // 挪到别处的语句也沿用
    for (std::size_t i = before.body.size(); i-- > 0;) {
        places[before.body[i].text] = static_cast<int>(i);
    }
    const std::vector<int> matched = Match(Texts(before.body), Texts(after.body));
    const int old_count = static_cast<int>(before.body.size());
    for (std::size_t i = 0; i <= after.body.size(); ++i) {
        const std::string* const previous = i > 0 ? &after.body[i - 1].text : nullptr;
        const std::string* const next = i < after.body.size() ? &after.body[i].text : nullptr;
        // 原来就挨着的两行不管，照原样。
        const int old_previous = i > 0 ? matched[i - 1] : -1;
        const int old_next = next ? matched[i] : old_count;
        if (NeedsBlank(previous, next) && !(i > 0 && old_previous >= 0 && old_next == old_previous + 1)) {
            const int old_blank = old_previous + 1;
            const bool existed = old_blank < old_count && (i == 0 || old_previous >= 0) &&
                                 before.body[static_cast<std::size_t>(old_blank)].text.empty();
            change.lines.push_back({0, existed ? old_blank : -1, true, false});
        }
        if (!next) {
            break;
        }
        project::CodeLine line{0, matched[i], next->empty(), !Unmask(*next).empty()};
        if (line.source_line < 0 && !line.blank) {
            const auto place = places.find(*next);
            line.source_line = place == places.end() ? -1 : place->second;
        }
        if (!line.masked && !reusable(*next)) {
            line.source_line = -1;
        }
        change.lines.push_back(line);
    }
    for (project::CodeLine& line : change.lines) {
        line.source_sub = line.source_line < 0 ? -1 : change.old;
    }
    change.old_lines = old_count;
    change.unchanged = change.in_place && static_cast<int>(change.lines.size()) == old_count;
    for (int i = 0; change.unchanged && i < old_count; ++i) {
        change.unchanged = change.lines[static_cast<std::size_t>(i)].source_line == i;
    }
}

// 找出每个要写入的子程序是由原来的哪一个改来的。
void PlanSubs(const std::vector<Block>& before, const std::vector<Block>& after, project::BlockChange& change) {
    const auto old_sub = [&](int i) -> const Sub& { return before[static_cast<std::size_t>(change.first + i)].sub; };
    const auto new_sub = [&](int i) -> const Sub& { return after[static_cast<std::size_t>(change.first + i)].sub; };
    std::vector<std::string_view> old_names;
    std::vector<std::string_view> new_names;
    for (int i = 0; i < change.removed; ++i) {
        old_names.push_back(NameOf(old_sub(i).head.front().text));
    }
    for (int i = 0; i < change.added; ++i) {
        new_names.push_back(NameOf(new_sub(i).head.front().text));
    }
    change.subs.resize(static_cast<std::size_t>(change.added));
    std::vector<bool> used(old_names.size());
    const auto pair = [&](int new_index, int old_index) {
        change.subs[static_cast<std::size_t>(new_index)].old = old_index;
        used[static_cast<std::size_t>(old_index)] = true;
    };
    const std::vector<int> matched = Match(old_names, new_names);
    for (int i = 0; i < change.added; ++i) {
        if (const int old = matched[static_cast<std::size_t>(i)]; old >= 0) {
            pair(i, old);
            change.subs[static_cast<std::size_t>(i)].in_place = SameText(old_sub(old).head, new_sub(i).head);
        }
    }
    for (int i = 0; i < change.added; ++i) {  // 挪了位置的
        for (int old = 0; old < change.removed && change.subs[static_cast<std::size_t>(i)].old < 0; ++old) {
            if (!used[static_cast<std::size_t>(old)] &&
                old_names[static_cast<std::size_t>(old)] == new_names[static_cast<std::size_t>(i)]) {
                pair(i, old);
            }
        }
    }
    int next = 0;
    for (int i = 0; i < change.added; ++i) {  // 改了名的，按先后顺序对上
        if (change.subs[static_cast<std::size_t>(i)].old >= 0) {
            continue;
        }
        while (next < change.removed && used[static_cast<std::size_t>(next)]) {
            ++next;
        }
        if (next < change.removed) {
            pair(i, next);
        }
    }
    static const Sub kNothing;
    for (int i = 0; i < change.added; ++i) {
        project::SubChange& sub = change.subs[static_cast<std::size_t>(i)];
        PlanLines(sub.old >= 0 ? old_sub(sub.old) : kNothing, new_sub(i), sub);
    }
    if (change.removed == change.added && std::ranges::all_of(change.subs, &project::SubChange::unchanged)) {
        change = {};  // 只是少写了 IDE 一定会有的空行
    }
}

// ---------------------------------------------------------------- 生成要写入的文本

// 流程语句以点开头，但这些只是标记，不是单独的语句。
bool IsFlow(std::string_view line) {
    if (!line.starts_with('.')) {
        return false;
    }
    constexpr std::string_view kNotFlow[] = {kSub, ".参数", ".局部变量", ".如果真结束", ".否则", ".如果结束", ".默认", ".判断结束"};
    return std::ranges::none_of(kNotFlow, [&](auto word) { return IsDeclaration(line, word); });
}

// 这一行成员有没有“传址”。名称、类型后面的第三格。
bool IsByAddress(std::string_view line) {
    for (int i = 0; i < 2; ++i) {
        const auto comma = line.find(',');
        if (comma == std::string_view::npos) {
            return false;
        }
        line.remove_prefix(comma + 1);
    }
    return Trim(line.substr(0, line.find(','))) == "传址";
}

// 把要写入的声明块转成 GBK。
std::string Encode(project::PageType type, const std::vector<Block>& blocks, project::BlockChange& change) {
    const bool is_code = type == project::PageType::kCode;
    int flows = 0;
    for (int i = change.first; i < change.first + change.added; ++i) {
        const Block& block = blocks[static_cast<std::size_t>(i)];
        const std::size_t begin = change.text.size();
        int members = 0;
        // 语句从哪一行开始，前面的空行都不写：变量之间的空行会变成没有名字的变量，IDE 又不输出它。
        const int body_line = block.sub.body.empty() ? 0 : block.sub.body.front().line;
        bool in_body = false;
        for (const auto& [line, number] : block.lines) {
            for (const char c : line) {
                if (c == '\t') {
                    return At(number) + "有制表符，IDE 会把它改掉。请换成空格";
                }
                if (static_cast<unsigned char>(c) < 0x20 || c == 0x7F) {
                    return At(number) + "有控制字符，IDE 会从这里截断。请去掉它";
                }
            }
            const std::string_view statement = Trim(line);
            if (number == body_line) {
                change.text += "\r\n";
                in_body = true;
            }
            if (statement.empty() && !in_body) {
                continue;
            }
            const std::string unmasked = Unmask(statement);
            if (!unmasked.empty()) {
                change.masked.push_back(flows);
            }
            flows += IsFlow(statement) ? 1 : 0;
            if (type == project::PageType::kDataType && IsDeclaration(statement, ".成员")) {
                if (IsByAddress(statement)) {
                    change.by_address.emplace_back(i - change.first, members);
                }
                ++members;
            }
            std::string bad;
            const std::optional<std::string> gbk = Utf8ToGbk(unmasked.empty() ? line : std::string_view(unmasked), bad);
            if (!gbk) {
                return At(number) + "的“" + bad + "”不在 GBK 字符集里，易语言源码不能保存它";
            }
            change.text += *gbk;
            change.text += "\r\n";
        }
        if (is_code && !change.subs.empty()) {
            project::SubChange& sub = change.subs[static_cast<std::size_t>(i - change.first)];
            sub.text_begin = begin;
            sub.text_size = change.text.size() - begin;
        }
    }
    return {};
}

// ---------------------------------------------------------------- 全角空格

constexpr std::string_view kWide = "\xA1\xA1";  // GBK 的全角空格

// position 处在文本字面量和注释以外时为真。position 要在一个字的开头。
bool InCode(std::string_view line, std::size_t position) {
    return names::RemarkBegin(std::string(line.substr(0, position)) + '\'') == position;
}

// 声明行里备注前面有几个逗号。不是声明行时为 0。line 是去掉缩进的 GBK。
int FieldsBeforeRemark(std::string_view line) {
    static const std::vector<std::pair<std::string, int>> kDeclarations = [] {
        std::vector<std::pair<std::string, int>> all;
        for (const auto& [word, commas] : std::initializer_list<std::pair<const wchar_t*, int>>{
                 {L".子程序", 3},     {L".参数", 3},       {L".局部变量", 4}, {L".程序集变量", 4}, {L".全局变量", 4},
                 {L".数据类型", 2},   {L".成员", 4},       {L".DLL命令", 5},  {L".程序集", 3}}) {
            all.emplace_back(ToGbk(word), commas);
        }
        return all;
    }();
    for (const auto& [word, commas] : kDeclarations) {
        if (line.starts_with(word)) {
            const std::string_view rest = line.substr(word.size());
            if (rest.empty() || rest.front() == ' ' || rest.starts_with(kWide)) {
                return commas;
            }
        }
    }
    return 0;
}

// line 里从 begin 起的一段空格有多长，wide 返回里面有没有全角的。
std::size_t SpaceRun(std::string_view line, std::size_t begin, bool& wide) {
    std::size_t end = begin;
    wide = false;
    while (end < line.size()) {
        if (line[end] == ' ') {
            ++end;
        } else if (line.substr(end).starts_with(kWide)) {
            end += kWide.size();
            wide = true;
        } else {
            break;
        }
    }
    return end - begin;
}

// 逗号前、左括号后、右括号前的空格，IDE 写入时会去掉，预览里也不留。
bool DroppedByIde(std::string_view line, std::size_t begin, std::size_t end) {
    const std::string_view before = line.substr(0, begin);
    const std::string_view after = line.substr(end);
    const auto starts = [&](std::string_view half, std::string_view wide) {
        return after.starts_with(half) || after.starts_with(wide);
    };
    return before.ends_with("(") || before.ends_with("\xA3\xA8") || starts(",", "\xA3\xAC") || starts(")", "\xA3\xA9");
}

// 一行里行首以外的部分。引号不配对时返回空。
std::optional<std::string> NarrowInside(std::string_view line) {
    const std::size_t remark = names::RemarkBegin(line);
    if (remark == line.size() && !InCode(line, line.size())) {
        return std::nullopt;
    }
    const int fields = FieldsBeforeRemark(line);
    std::string result;
    std::size_t copied = 0;
    int commas = 0;
    for (std::size_t i = 0; i < remark;) {
        bool wide = false;
        if (const std::size_t run = SpaceRun(line, i, wide); run > 0) {
            if (wide && InCode(line, i)) {
                const std::size_t end = i + run;
                result.append(line.substr(copied, i - copied));
                result += end == line.size()           ? ""
                          : end == remark && !fields   ? "  "
                          : DroppedByIde(line, i, end) ? ""
                                                       : " ";
                copied = end;
            }
            i += run;
            continue;
        }
        const bool comma = line[i] == ',' || line.substr(i).starts_with("\xA3\xAC");
        if (fields && comma && InCode(line, i) && ++commas == fields) {
            break;  // 后面是备注
        }
        i += line[i] & 0x80 ? 2 : 1;
    }
    return result.append(line.substr(copied));
}

// 语句开头的关键字是不是这里面的一个。
bool StartsWithWord(std::string_view line, std::initializer_list<std::string_view> words) {
    const std::string unmasked = Unmask(line);
    const std::string_view plain = unmasked.empty() ? Trim(line) : std::string_view(unmasked);
    return std::ranges::any_of(words, [&](std::string_view word) {
        return plain.starts_with(word) && EndsWord(plain.substr(word.size()));
    });
}

// 接在 previous 后面的语句 line 应该缩进几个空格。
std::size_t IndentAfter(std::string_view previous, std::string_view line) {
    if (previous.empty() || FieldsBeforeRemark(ToGbk(FromUtf8(Trim(previous))))) {
        return 0;
    }
    std::size_t indent = std::min(previous.find_first_not_of(' '), previous.size());
    if (StartsWithWord(previous, {".如果", ".如果真", ".否则", ".判断开始", ".判断", ".默认", ".判断循环首",
                                  ".循环判断首", ".计次循环首", ".变量循环首"})) {
        indent += 4;
    }
    if (StartsWithWord(line, {".否则", ".如果结束", ".如果真结束", ".判断", ".默认", ".判断结束", ".判断循环尾",
                              ".循环判断尾", ".计次循环尾", ".变量循环尾"})) {
        indent -= std::min<std::size_t>(indent, 4);
    }
    return indent;
}

// 这次新写的“.' ”行只能是流程语句。普通语句解析器认不出来，写进去以后整行就没了；“否则”“默认”和三种结束行
// 在工程里只是 1 字节的标记，没有地方存屏蔽，IDE 屏蔽整块以后也照样输出成没屏蔽的。
std::string CheckMasks(std::string_view old_text, std::string_view new_text) {
    std::unordered_set<std::string> old_masked;
    for (const std::string_view line : Lines(old_text)) {
        if (const std::string unmasked = Unmask(line); !unmasked.empty()) {
            old_masked.insert(unmasked);
        }
    }
    int number = 0;
    for (const std::string_view line : Lines(new_text)) {
        ++number;
        const std::string unmasked = Unmask(line);
        if (!unmasked.empty() && StartsWithWord(unmasked, {".否则", ".默认", ".如果结束", ".如果真结束", ".判断结束"})) {
            return At(number) + "的“.' " + unmasked.substr(1) + "”要写成“" + unmasked + "”：屏蔽整块时，“.否则”“.默认”“.如果结束”"
                   "“.如果真结束”“.判断结束”这几种行都不加屏蔽号，IDE 不能屏蔽它们；其他行照常逐行屏蔽";
        }
        // 全角左括号前面只有名称时，才是语句自己的括号；参数和注释里的不管。
        const std::size_t wide = unmasked.find("\xEF\xBC\x88");
        const std::string_view word = Trim(std::string_view(unmasked).substr(0, wide));
        if (!unmasked.empty() && !old_masked.contains(unmasked) && wide != std::string::npos &&
            word.find_first_of(" ('") == std::string_view::npos && IsBlockStatement(word)) {
            return At(number) + "的“.' " + unmasked.substr(1) + "”用了全角括号“（”，屏蔽的流程语句要用半角括号“(”";
        }
        if (!unmasked.empty() && !old_masked.contains(unmasked) && !IsBlockStatement(line)) {
            const std::string statement = unmasked.substr(1);
            return At(number) + "的“.' " + statement + "”不能这样屏蔽：开头的“.' ”只能屏蔽流程语句（如果、判断、循环）。" +
                   "普通语句要屏蔽，去掉开头的点，写成“' " + statement + "”；如果本来是流程语句，请检查它的名称有没有写错";
        }
    }
    return {};
}

}  // namespace

bool IsSoundCode(std::string_view marks) {
    // 必须挨在一起的两个标记。
    const auto joined = [](char first, char second) {
        constexpr std::string_view kPairs[] = {"\x6D\x6E", "\x53\x6E", "\x53\x6F", "\x51\x72",
                                               "\x52\x73", "\x54\x74", "\x55\x71"};
        return std::ranges::any_of(kPairs, [&](std::string_view pair) { return pair[0] == first && pair[1] == second; });
    };
    std::string open;  // 还没结束的流程，记它接下来应该出现的分界
    char previous = 0;
    for (std::size_t i = 0; i < marks.size(); ++i) {
        const char mark = marks[i];
        const char next = i + 1 < marks.size() ? marks[i + 1] : '\0';
        if (mark >= 0x50 && mark <= 0x55) {  // 分界：0x50 是“否则”，0x53 是一个“判断”分支的末尾，其他是整个流程的末尾
            const bool empty = previous == 0x6B || previous == 0x50 || previous == 0x6E || previous == 0x6F;
            if (empty || open.empty() || open.back() != mark || (mark != 0x50 && !joined(mark, next))) {
                return false;
            }
            if (mark == 0x50) {
                open.back() = 0x51;
            } else if (mark == 0x53) {
                open.back() = next == 0x6F ? 0x54 : 0x53;
            } else {
                open.pop_back();
            }
        } else if (mark == 0x6B) {  // 如果
            open += '\x50';
        } else if (mark == 0x6C) {  // 如果真
            open += '\x52';
        } else if (mark == 0x70) {  // 循环首
            open += '\x55';
        } else if (mark == 0x6D) {  // 判断开始
            open += '\x53';
            if (!joined(mark, next)) {
                return false;
            }
        } else if (mark != 0x6A && !joined(previous, mark)) {
            return false;  // 分支和结束的标记，没有跟在自己的分界后面
        }
        previous = mark;
    }
    return !marks.empty() && open.empty();
}

bool IsBlockStatement(std::string_view line) {
    return StartsWithWord(line, {".如果", ".如果真", ".否则", ".如果结束", ".如果真结束", ".判断开始", ".判断", ".默认",
                                 ".判断结束", ".判断循环首", ".判断循环尾", ".循环判断首", ".循环判断尾",
                                 ".计次循环首", ".计次循环尾", ".变量循环首", ".变量循环尾"});
}

std::string NarrowSpaces(std::string_view old_text, std::string new_text) {
    if (new_text.find("\xE3\x80\x80") == std::string::npos) {  // UTF-8 的全角空格
        return new_text;
    }
    const std::vector<std::string_view> old_lines = Lines(old_text);
    const std::unordered_set<std::string_view> unchanged(old_lines.begin(), old_lines.end());
    std::string result;
    std::string previous;  // 上一个不空的行
    for (const std::string_view line : Lines(new_text)) {
        std::string narrowed(line);
        std::string bad;
        if (const std::optional<std::string> gbk = Utf8ToGbk(line, bad);
            gbk && !unchanged.contains(line) && gbk->find(kWide) != std::string::npos) {
            bool wide = false;
            const std::size_t lead = SpaceRun(*gbk, 0, wide);
            std::string_view body = std::string_view(*gbk).substr(lead);
            // 屏蔽的流程语句开头的“.' ”不是注释。
            const std::string_view mask = body.starts_with(".' ") ? body.substr(0, 3) : std::string_view();
            if (const std::optional<std::string> inside = NarrowInside(body.substr(mask.size()))) {
                const std::string content = GbkToUtf8(std::string(mask) + *inside);
                const std::size_t indent = !wide ? lead : content.empty() ? 0 : IndentAfter(previous, content);
                narrowed = std::string(indent, ' ') + content;
            }
        }
        if (!Trim(narrowed).empty()) {
            previous = narrowed;
        }
        result += narrowed;
        result += '\n';
    }
    if (!new_text.ends_with('\n') && !result.empty()) {
        result.pop_back();
    }
    return result;
}

std::string Excerpt(std::string_view line, std::size_t column) {
    constexpr std::size_t kLength = 200;
    constexpr std::size_t kBefore = 60;
    std::vector<std::size_t> starts;  // 每个字从第几个字节开始
    for (std::size_t i = 0; i < line.size(); ++i) {
        if ((line[i] & 0xC0) != 0x80) {
            starts.push_back(i);
        }
    }
    if (starts.size() <= kLength) {
        return std::string(line);
    }
    const std::size_t first = std::min(column > kBefore ? column - kBefore : 0, starts.size() - kLength);
    const std::size_t last = first + kLength;
    const std::size_t end = last < starts.size() ? starts[last] : line.size();
    return (first ? "…" : "") + std::string(line.substr(starts[first], end - starts[first])) + (end < line.size() ? "…" : "");
}

std::map<int, std::vector<int>> FindInLines(std::string_view text, const std::vector<std::string>& patterns,
                                            std::map<int, int>* columns) {
    std::map<int, std::vector<int>> hits;
    std::map<int, std::pair<std::size_t, std::size_t>> firsts;  // 行号 → 行首、最靠前的命中处
    for (std::size_t i = 0; i < patterns.size(); ++i) {
        int line = 1;
        std::size_t counted = 0;
        for (std::size_t at = text.find(patterns[i]); at != text.npos;) {
            line += static_cast<int>(std::count(text.begin() + counted, text.begin() + at, '\n'));
            counted = at;
            hits[line].push_back(static_cast<int>(i));
            if (columns) {
                const auto found = firsts.find(line);
                if (found == firsts.end()) {
                    const std::size_t newline = text.rfind('\n', at);
                    firsts.emplace(line, std::pair{newline == text.npos ? 0 : newline + 1, at});
                } else {
                    found->second.second = std::min(found->second.second, at);
                }
            }
            // 每行只要第一处，直接跳到下一行。
            const std::size_t end = text.find('\n', at);
            at = end == text.npos ? end : text.find(patterns[i], end + 1);
        }
    }
    for (const auto& [line, where] : firsts) {
        (*columns)[line] = static_cast<int>(std::count_if(text.begin() + where.first, text.begin() + where.second,
                                                          [](char c) { return (c & 0xC0) != 0x80; }));
    }
    return hits;
}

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

std::string MoveBlanks(std::string_view text, const std::vector<std::pair<int, int>>& moves) {
    if (moves.empty()) {
        return std::string(text);
    }
    std::vector<Line> lines;
    for (const std::string_view line : Lines(text)) {
        lines.push_back({line, static_cast<int>(lines.size()) + 1});
    }
    std::string result;
    for (const Line& line : Moved(lines, moves)) {
        result.append(line.text).append("\n");
    }
    return result;
}

std::string AddGaps(std::string_view text) {
    std::string result;
    bool in_head = false;  // 还在子程序的声明部分
    bool missing = false;  // 声明的最后一行后面还没有空行
    for (const std::string_view line : Lines(text)) {
        const std::string content = Normalize(line);
        const Word word = WordOf(content);
        if (missing && !content.empty() && word != Word::kVar) {
            result += '\n';
        }
        in_head = word == Word::kSub || (in_head && (word == Word::kVar || content.empty()));
        missing = in_head && !content.empty();
        result.append(line).append("\n");
    }
    return missing ? result + '\n' : result;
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
    bool in_head = false;  // 还在子程序的声明部分
    for (const std::string_view line : Lines(text)) {
        ++number;
        if (line.starts_with('.')) {
            const auto keyword = std::ranges::find_if(kKeywords, [&](auto word) { return IsDeclaration(line, word); });
            if (keyword != std::end(kKeywords)) {
                const std::string_view rest = line.substr(keyword->size());
                items.push_back({Trim(rest.substr(0, rest.find(','))), line, number, number, *keyword == kSub});
                in_head = items.back().is_sub;
                continue;
            }
        }
        const bool blank = Trim(line).empty();
        if (!items.empty() && (!blank || (in_head && items.back().last_line == number - 1))) {
            items.back().last_line = number;
        }
        in_head = in_head && !blank && (IsDeclaration(line, ".参数") || IsDeclaration(line, ".局部变量"));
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
    std::vector<BodyLine> x = Flatten(ParsePage(a));
    std::vector<BodyLine> y = Flatten(ParsePage(b));
    const auto first = [&] {
        const auto [i, j] = std::ranges::mismatch(x, y, {}, &BodyLine::text, &BodyLine::text);
        return Difference{i == x.end() ? 0 : i->line, j == y.end() ? 0 : j->line};
    };
    const Difference any = first();
    const auto blank = [](const BodyLine& line) { return line.text.empty(); };
    std::erase_if(x, blank);
    std::erase_if(y, blank);
    const Difference statement = first();
    return statement.line_a || statement.line_b ? statement : any;
}

bool SameCode(std::string_view a, std::string_view b) {
    return SameText(Flatten(ParsePage(a)), Flatten(ParsePage(b)));
}

std::vector<std::vector<BodyLine>> Bodies(std::string_view text, bool complete) {
    std::vector<std::vector<BodyLine>> bodies;
    for (Sub& sub : ParsePage(text).subs) {
        bodies.push_back(complete ? CompleteBody(sub) : std::move(sub.body));
    }
    return bodies;
}

std::string ParseAssemblyHead(std::string_view line, AssemblyHead& head, int line_number, bool strict) {
    if (line.ends_with('\r')) {
        line.remove_suffix(1);
    }
    if (strict) {
        for (const char c : line) {
            if (c == '\t') {
                return At(line_number) + "有制表符，IDE 会把它改掉。请换成空格";
            }
            if (static_cast<unsigned char>(c) < 0x20 || c == 0x7F) {
                return At(line_number) + "有控制字符，IDE 会从这里截断。请去掉它";
            }
        }
        std::string bad;
        if (!Utf8ToGbk(line, bad)) {
            return At(line_number) + "的“" + bad + "”不在 GBK 字符集里，易语言源码不能保存它";
        }
    }
    if (!IsDeclaration(line, kAssembly)) {
        return At(line_number) + "不是“.程序集”行";
    }
    std::string_view fields[4];
    std::string_view rest = Trim(line.substr(kAssembly.size()));
    for (int i = 0; i < 3; ++i) {
        const std::size_t comma = rest.find(',');
        if (comma == std::string_view::npos) {
            fields[i] = Trim(rest);
            rest = {};
            break;
        }
        fields[i] = Trim(rest.substr(0, comma));
        rest.remove_prefix(comma + 1);
    }
    fields[3] = Trim(rest);
    if (strict && !fields[2].empty() && fields[2] != "公开") {
        return At(line_number) + "的“.程序集”行格式不对：公开那一格只能留空或写“公开”，不能写“" + std::string(fields[2]) + "”";
    }
    head = {std::string(fields[0]), std::string(fields[1]), fields[2] == "公开", std::string(fields[3])};
    return {};
}

std::string FormatAssemblyHead(std::string_view name, std::string_view base, bool is_public, std::string_view remark,
                               bool gbk) {
    static const std::string kHeadGbk = ToGbk(L".程序集 ");
    static const std::string kPublicGbk = ToGbk(L"公开");
    std::string line = (gbk ? kHeadGbk : std::string(".程序集 ")) + std::string(name);
    int commas = 1;
    const auto put = [&](std::string_view field) {
        if (field.empty()) {
            ++commas;
            return;
        }
        while (commas-- > 0) {
            line += ", ";
        }
        commas = 1;
        line += field;
    };
    put(base);
    put(is_public ? (gbk ? std::string_view(kPublicGbk) : std::string_view("公开")) : std::string_view());
    put(remark);
    return line;
}

std::string PlanChange(project::PageType type, std::string_view old_text, std::string_view new_text,
                       project::PageChange& change) {
    if (type == project::PageType::kConstant) {
        return "常量表不能修改，请改用 write_constants";
    }
    if (type == project::PageType::kPicture || type == project::PageType::kSound) {
        return "图片和声音表不能修改，请改用 add_resource 或 delete_resource";
    }
    if (KeywordOf(type).empty()) {
        return "这一页不能修改。目前只能修改程序集、类、全局变量、数据类型和 DLL 命令";
    }
    Declarations before;
    Declarations after;
    if (!Split(type, old_text, before).empty()) {
        return "这一页现在的内容不能按声明切分，没有修改";
    }
    if (std::string problem = Split(type, new_text, after); !problem.empty()) {
        return problem;
    }
    if (type == project::PageType::kCode && before.head != after.head) {
        AssemblyHead old_head;
        AssemblyHead new_head;
        if (std::string problem = ParseAssemblyHead(before.head, old_head, before.head_line, false); !problem.empty()) {
            return "这一页原来的“.程序集”行无法解析：" + problem;
        }
        if (std::string problem = ParseAssemblyHead(after.head, new_head, after.head_line, true); !problem.empty()) {
            return problem;
        }
        if (old_head.name != new_head.name) {
            return "不能通过写入页面修改程序集或类的名称，请改用 rename_item 或 edit_code_item";
        }
        std::string unused;
        if (AsciiLower(old_head.base) != AsciiLower(new_head.base)) {
            change.head.change_base = true;
            change.head.base = Utf8ToGbk(new_head.base, unused).value_or(std::string());
        }
        if (old_head.is_public != new_head.is_public) {
            change.head.change_public = true;
            change.head.is_public = new_head.is_public;
        }
        if (old_head.remark != new_head.remark) {
            change.head.change_remark = true;
            change.head.remark = Utf8ToGbk(new_head.remark, unused).value_or(std::string());
        }
    }
    if (std::string problem = CheckMasks(old_text, new_text); !problem.empty()) {
        return problem;
    }
    change.var_count = static_cast<int>(before.vars.size());
    change.block_count = static_cast<int>(before.blocks.size());
    Compare(before.vars, after.vars, false, change.vars);
    if (type == project::PageType::kCode) {
        change.moved = RestoreGaps(before.blocks, after.blocks);
    }
    const bool whole_item = type == project::PageType::kDataType || type == project::PageType::kDllCommand;
    Compare(before.blocks, after.blocks, whole_item, change.blocks);
    if (type == project::PageType::kCode && change.blocks.added > 0) {
        PlanSubs(before.blocks, after.blocks, change.blocks);
    }
    std::string problem = Encode(project::PageType::kGlobalVar, after.vars, change.vars);
    return problem.empty() ? Encode(type, after.blocks, change.blocks) : problem;
}

}  // namespace code_text
