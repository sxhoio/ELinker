#include "ide/rename.h"

#include <epl_sdk.h>

#include <algorithm>
#include <cstring>
#include <iterator>
#include <set>
#include <utility>

#include "ide/access.h"
#include "ide/entries.h"
#include "ide/gbk.h"
#include "ide/page_writer.h"
#include "text.h"

// ---------------------------------------------------------------- 纯文字处理

namespace names {
namespace {

// 一个字符占几个字节。
std::size_t CharSize(std::string_view text, std::size_t at) {
    return (text[at] & 0x80) && at + 1 < text.size() ? 2 : 1;
}

std::uint16_t CodeAt(std::string_view text, std::size_t at) {
    const auto high = static_cast<unsigned char>(text[at]);
    return CharSize(text, at) == 1 ? high : static_cast<std::uint16_t>(high << 8 | static_cast<unsigned char>(text[at + 1]));
}

// 能不能出现在名称里，规则和 IDE 的 0x503760 相同。
bool IsNameChar(std::uint16_t code) {
    if (code < 0x100) {
        return code == '_' || (code >= '0' && code <= '9') || (code >= 'A' && code <= 'Z') || (code >= 'a' && code <= 'z');
    }
    const int high = code >> 8;
    const int low = code & 0xFF;
    return high <= 0xA0 || high >= 0xAA || code == 0xA960 ||
           (high == 0xA3 && (code == 0xA3DF || (low >= 0xB0 && low <= 0xB9) || (low >= 0xC1 && low <= 0xDA) ||
                             (low >= 0xE1 && low <= 0xFA))) ||
           (high == 0xA4 && low >= 0xA1 && low <= 0xF3) || (high == 0xA5 && low >= 0xA1 && low <= 0xF6);
}

// 解析器把全角标点当成对应的半角。这里只转换和名称有关的。
char Punctuation(std::uint16_t code) {
    switch (code) {
        case 0xA1A1: return ' ';
        case 0xA1A3:
        case 0xA3AE: return '.';
        case 0xA3A8: return '(';
        case 0xA3A6: return '&';
        case 0xA3A3: return '#';
        case 0xA1B0:
        case 0xA1B1: return '"';
        case 0xA1AE:
        case 0xA1AF: return '\'';
        default: return code < 0x80 ? static_cast<char>(code) : '\x01';
    }
}

// 被屏蔽的流程语句以“.' ”开头，后面仍然是代码。
std::size_t CodeBegin(std::string_view line) {
    const std::size_t indent = std::min(line.find_first_not_of(' '), line.size());
    return line.substr(indent).starts_with(".' ") ? indent + 3 : indent;
}

std::vector<std::string_view> SplitLines(std::string_view text) {
    std::vector<std::string_view> lines;
    while (!text.empty()) {
        const auto end = text.find('\n');
        lines.push_back(text.substr(0, end == std::string_view::npos ? end : end + 1));
        text.remove_prefix(lines.back().size());
    }
    return lines;
}

}  // namespace

std::vector<Token> Tokens(std::string_view line) {
    std::vector<Token> tokens;
    bool in_text = false;
    char last = 0;        // 前一个不是空格的符号；是名称时为 0
    bool open = false;    // 最后一个名称后面还没有遇到别的符号
    for (std::size_t i = CodeBegin(line); i < line.size();) {
        const std::uint16_t code = CodeAt(line, i);
        if (!in_text && IsNameChar(code)) {
            const std::size_t begin = i;
            while (i < line.size() && IsNameChar(CodeAt(line, i))) {
                i += CharSize(line, i);
            }
            tokens.push_back({begin, i, last, 0});
            last = 0;
            open = true;
            continue;
        }
        const char mark = Punctuation(code);
        i += CharSize(line, i);
        if (mark == '"') {
            in_text = !in_text;
        } else if (in_text) {
            continue;
        } else if (mark == '\'') {
            break;
        }
        if (mark == ' ' || mark == '\r' || mark == '\n') {
            continue;
        }
        if (open && (mark == '#' || mark == '@')) {
            continue;  // 名称后面的 # 和 @ 用来区分同名的东西
        }
        if (open && (mark == '(' || mark == '.')) {
            tokens.back().after = mark;
        }
        open = false;
        last = mark == '.' || mark == '&' || mark == '#' ? mark : '\0';
    }
    return tokens;
}

std::size_t RemarkBegin(std::string_view text) {
    bool in_text = false;
    for (std::size_t i = 0; i < text.size(); i += CharSize(text, i)) {
        const char mark = Punctuation(CodeAt(text, i));
        if (mark == '\'' && !in_text) {
            return i;
        }
        in_text ^= mark == '"';
    }
    return text.size();
}

std::string Fold(std::string_view text) {
    std::string folded(text);
    for (std::size_t i = 0; i < folded.size(); i += CharSize(folded, i)) {
        if (folded[i] >= 'A' && folded[i] <= 'Z') {
            folded[i] += 'a' - 'A';
        }
    }
    return folded;
}

std::optional<int> CountRenamed(std::string_view before, std::string_view after, const Pairs& pairs) {
    const auto old_lines = SplitLines(before);
    const auto new_lines = SplitLines(after);
    if (old_lines.size() != new_lines.size()) {
        return std::nullopt;
    }
    int count = 0;
    for (std::size_t i = 0; i < old_lines.size(); ++i) {
        if (old_lines[i] == new_lines[i]) {
            continue;
        }
        std::string_view a = old_lines[i];
        std::string_view b = new_lines[i];
        const auto old_tokens = Tokens(a);
        const auto new_tokens = Tokens(b);
        if (old_tokens.size() != new_tokens.size()) {
            return std::nullopt;
        }
        std::size_t x = 0;
        std::size_t y = 0;
        for (std::size_t k = 0; k < old_tokens.size(); ++k) {
            const Token& from = old_tokens[k];
            const Token& to = new_tokens[k];
            const std::string_view old_name = a.substr(from.begin, from.end - from.begin);
            const std::string_view new_name = b.substr(to.begin, to.end - to.begin);
            if (a.substr(x, from.begin - x) != b.substr(y, to.begin - y)) {
                return std::nullopt;
            }
            if (old_name != new_name) {
                const auto pair = pairs.find(Fold(old_name));
                if (pair == pairs.end() || pair->second != new_name) {
                    return std::nullopt;
                }
                ++count;
            }
            x = from.end;
            y = to.end;
        }
        if (a.substr(x) != b.substr(y)) {
            return std::nullopt;
        }
    }
    return count;
}

std::string ReplaceInCode(std::string_view text, const Pairs& calls, const Pairs& variables, std::vector<int>* touched) {
    const std::string declarations[] = {ToGbk(L".子程序"), ToGbk(L".参数"), ToGbk(L".局部变量")};
    std::string result;
    int number = 0;
    for (const std::string_view line : SplitLines(text)) {
        std::size_t copied = 0;
        const bool declaration = std::ranges::any_of(declarations, [&](const std::string& word) { return line.starts_with(word); });
        if (!declaration) {
            for (const Token& token : Tokens(line)) {
                if (token.before == '.' || token.before == '#') {
                    continue;
                }
                const bool call = token.before == '&' || token.after == '(';
                const Pairs& pairs = call ? calls : variables;
                const auto pair = pairs.find(Fold(line.substr(token.begin, token.end - token.begin)));
                if (pair == pairs.end()) {
                    continue;
                }
                result.append(line, copied, token.begin - copied).append(pair->second);
                copied = token.end;
                if (touched && !call && (touched->empty() || touched->back() != number)) {
                    touched->push_back(number);
                }
            }
        }
        result.append(line, copied);
        ++number;
    }
    return result;
}

bool IsSubLine(std::string_view line) {
    static const std::string keyword = ToGbk(L".子程序 ");
    return line.starts_with(keyword);
}

bool Mentions(std::string_view line, const std::string& name) {
    const std::string text = Fold(line);
    const std::string wanted = Fold(name);
    if (wanted.size() <= CharSize(wanted, 0) || text.find(wanted) == std::string::npos) {
        return false;  // 只有一个字的名称到处都是，列出来没有用
    }
    // 声明行里，名称和类型后面的都是说明文字。
    const std::size_t indent = std::min(text.find_first_not_of(' '), text.size());
    const bool declaration = text.substr(indent, 1) == "." && text.find('(') == std::string::npos;
    std::size_t remark = declaration ? text.find(',') : std::string::npos;
    remark = remark == std::string::npos ? remark : text.find(',', remark + 1);
    const std::vector<Token> tokens = Tokens(line);
    const auto is_letter = [&](std::size_t at) { return at < text.size() && !(text[at] & 0x80) && IsNameChar(CodeAt(text, at)); };
    for (std::size_t i = 0; i < text.size(); i += CharSize(text, i)) {
        const std::size_t end = i + wanted.size();
        if (text.compare(i, wanted.size(), wanted) == 0 &&
            (i > remark || std::ranges::none_of(tokens, [&](const Token& each) { return each.begin <= i && end <= each.end; })) &&
            // 英文名称要前后断开。前一个字节是汉字的后一半时不会误判：汉字不和英文名称相连。
            (wanted.front() & 0x80 || i == 0 || !is_letter(i - 1)) && (wanted.back() & 0x80 || !is_letter(end))) {
            return true;
        }
    }
    return false;
}

std::vector<std::pair<std::string, std::string>> PairNames(const std::vector<std::string>& before,
                                                           const std::vector<std::string>& after) {
    // 最长公共子序列：common[i][j] 是 before 从 i 起、after 从 j 起相同的个数。
    const std::size_t rows = before.size();
    const std::size_t columns = after.size();
    std::vector<std::vector<int>> common(rows + 1, std::vector<int>(columns + 1));
    const auto same = [&](std::size_t i, std::size_t j) { return Fold(before[i]) == Fold(after[j]); };
    for (std::size_t i = rows; i-- > 0;) {
        for (std::size_t j = columns; j-- > 0;) {
            common[i][j] = same(i, j) ? common[i + 1][j + 1] + 1 : std::max(common[i + 1][j], common[i][j + 1]);
        }
    }
    const auto contains = [](const std::vector<std::string>& list, const std::string& name) {
        return std::ranges::any_of(list, [&](const std::string& each) { return Fold(each) == Fold(name); });
    };
    std::vector<std::pair<std::string, std::string>> pairs;
    std::size_t i = 0;
    std::size_t j = 0;
    while (i < rows || j < columns) {
        const std::size_t first_i = i;
        const std::size_t first_j = j;
        while (!(i < rows && j < columns && same(i, j)) && (i < rows || j < columns)) {
            (j == columns || (i < rows && common[i + 1][j] >= common[i][j + 1]) ? i : j)++;
        }
        if (i - first_i == j - first_j) {
            for (std::size_t k = 0; k < i - first_i; ++k) {
                // 换了位置的名称不算改名。
                if (!contains(after, before[first_i + k]) && !contains(before, after[first_j + k])) {
                    pairs.emplace_back(before[first_i + k], after[first_j + k]);
                }
            }
        }
        if (i < rows && j < columns) {
            if (before[i] != after[j]) {
                pairs.emplace_back(before[i], after[j]);  // 只改了大小写
            }
            ++i;
            ++j;
        }
    }
    return pairs;
}

}  // namespace names

// ---------------------------------------------------------------- 在 IDE 里改名

namespace project {

using namespace access;
using names::Fold;
using Reason = Error::Reason;

namespace {

// 窗口对象里的偏移，和 form_access.h 相同。
constexpr std::size_t kFormAssembly = 0x08;
constexpr std::size_t kFormName = 0x0C;
constexpr std::size_t kFormRecords = 0x14;
// 改组件或窗口的名称，并记入撤销。id 为 0 表示窗口自己，what 为 0 表示名称。
const auto SetFormName = reinterpret_cast<void(__stdcall*)(void* form, std::uint32_t form_id, std::uint32_t id, const void* name,
                                                           int what)>(ide_version::Moved(0x510E10));
// 为 1 时，上面的函数会顺带把“_旧名_”开头的子程序也改名，但不改代码里的引用。用户可以在“系统配置”里改这个开关。
constexpr std::uintptr_t kRenameEventSubs = 0x675550;

const std::size_t kLostNames = ide_version::ProjectField(0x2F4);  // 工程里的“失效编号 → 名称”对照表

template <class Result, class... Arguments>
Result Virtual(void* object, std::size_t slot, Arguments... arguments) {
    void* const function = Field<void*>(Field<void*>(object, 0), slot);
    return reinterpret_cast<Result(__thiscall*)(void*, Arguments...)>(function)(object, arguments...);
}

void* Inside(void* object, std::size_t offset) {
    return &Field<std::byte>(object, offset);
}

std::string Bytes(std::uint32_t value) {
    return {reinterpret_cast<const char*>(&value), sizeof(value)};
}

// IDE 用的 CString。
class String {
public:
    explicit String(const std::string& text = {}) { entries::InitString(&text_, text.c_str()); }
    ~String() { entries::FreeString(&text_); }
    String(const String&) = delete;
    String& operator=(const String&) = delete;
    void* get() { return &text_; }
    std::string text() const { return text_; }

private:
    const char* text_ = nullptr;
};

// ---------------------------------------------------------------- 工程里的东西

// 依次处理记录集合里的每一条：work(编号, 名称, 第几条)。
template <class Work>
void ForEachRecord(void* records, Work work) {
    const int count = RecordCount(records);
    for (int i = 0; i < count; ++i) {
        const auto* data = Field<const std::uint32_t*>(records, 0x10);
        const void* record = reinterpret_cast<const std::byte*>(data + 2 * count) + data[count + i] + 4;
        work(data[i], std::string_view(Virtual<const char*>(records, 0x14, record)), i);
    }
}

// 是不是模块带来的，页里不显示。窗口组件的集合没有这一项，不能问。
bool IsHidden(void* records, int index) {
    return Virtual<int>(records, 0x1C, index) != 0;
}

bool SameName(std::string_view name, const std::string& folded) {
    return name.size() == folded.size() && Fold(name) == folded;
}

// 集合里叫这个名称的有几条，编号是 except 的不算。
int CountName(void* records, const std::string& folded, std::uint32_t except = 0) {
    int count = 0;
    ForEachRecord(records, [&](std::uint32_t id, std::string_view name, int) { count += id != except && SameName(name, folded); });
    return count;
}

struct Sub {
    std::uint32_t id;
    void* object;

    std::uint32_t owner() const { return Field<std::uint32_t>(object, 0x0C); }
    std::string_view name() const { return Text(object, 0); }
    std::string_view code() const {
        const auto size = Field<std::uint32_t>(object, 0xCC);
        return size ? std::string_view(Field<const char*>(object, 0xC4), size) : std::string_view();
    }
    bool uses(const std::string& bytes) const { return code().find(bytes) != std::string_view::npos; }
    int statements() const { return static_cast<int>(Field<std::uint32_t>(object, 0x68) / 4); }
    // 前面的语句变长以后位置会移动，所以每次重新取。
    int offset(int index) const { return Field<const int*>(object, 0x60)[index]; }
    const char* data(int index) const { return code().data() + offset(index); }
    // 还是原文、没有检查过的语句的文字；检查过的返回空。
    std::string_view loose(int index) const { return loose_at(offset(index)); }
    std::string_view loose_at(int at) const {
        const char* statement = code().data() + at;
        const bool unchecked = Field<std::uint16_t>(statement, 7) & 0x40 && entries::GetStatementSize(statement) > 13;
        return unchecked ? std::string_view(statement + 13, std::strlen(statement + 13)) : std::string_view();
    }
};

std::vector<Sub> AllSubs() {
    std::vector<Sub> subs;
    const Table table(Part(kSubs));
    for (std::uint32_t i = 0; i < table.count; ++i) {
        subs.push_back({table.ids[i], table.object(i)});
    }
    return subs;
}

// 依次处理代码里的每条语句：work(位置, 长度)。skip_blocks 为真时跳过整块屏蔽的代码：它前面的注释里记着长度，
// 里面的语句变长就对不上了。work 里不能改变语句的长度。
template <class Work>
void ForEachStatement(std::string_view code, bool skip_blocks, Work work) {
    constexpr std::uint16_t kBlock = 0x08;
    for (std::size_t at = 0; at < code.size();) {
        const char mark = code[at];
        if (mark != 0x6A && mark != 0x6B && mark != 0x6C && mark != 0x6E && mark != 0x70 && mark != 0x71) {
            ++at;
            continue;
        }
        const char* const statement = &code[at];
        const auto size = static_cast<std::size_t>(entries::GetStatementSize(statement));
        work(static_cast<int>(at), size);
        const bool block = Field<std::uint16_t>(statement, 5) == 0xFFFF && Field<std::uint16_t>(statement, 7) & kBlock;
        at += size + (skip_blocks && block ? Field<std::uint32_t>(statement, 1) : 0);
    }
}

// 换掉一条语句的数据，并记入撤销。
void ReplaceData(const Sub& sub, int offset, const std::string& data) {
    entries::Buffer buffer;
    entries::InitBuffer(&buffer);
    if (entries::AppendBuffer(&buffer, data.data(), static_cast<int>(data.size()))) {
        entries::ReplaceStatement(sub.id, sub.object, offset, &buffer);
    }
    entries::FreeBuffer(&buffer);
}

struct Lost {
    std::uint32_t id;
    std::string name;
};

std::vector<Lost> LostNames() {
    std::vector<Lost> found;
    void* const table = Part(kLostNames);
    const auto count = static_cast<std::uint32_t>(RecordCount(table));
    const auto* data = Field<const std::uint32_t*>(table, 0x10);  // 编号、哈希、偏移各 count 个，然后是名称
    for (std::uint32_t i = 0; i < count; ++i) {
        found.push_back({data[i], reinterpret_cast<const char*>(data + 3 * count) + data[2 * count + i]});
    }
    return found;
}

// 声明删掉以后又撤销回来的，编号还留在对照表里，但是并没有失效。
bool IsBack(std::uint32_t id) {
    return Table(Part(kSubs)).find(id) || Table(Part(kDllCommands)).find(id);
}

bool IsClass(std::uint32_t assembly) {
    return assembly >> 28 == 4;  // 普通程序集是 0，窗口程序集是 1
}

// 各个窗口程序集里的事件子程序可以同名，例如几个窗口都有“_按钮1_被单击”。程序的入口只能有一个。
bool AreEventTwins(std::uint32_t assembly, std::uint32_t other, std::string_view name) {
    static const std::string entry = ToGbk(L"_启动子程序");
    return assembly != other && assembly >> 28 == 1 && other >> 28 == 1 && name.starts_with('_') && name != entry;
}

// 按名称关联时能互相代替的归为一组，例如删掉 DLL 命令后又建了同名的子程序。
enum class Group { kNone, kCall, kVariable, kMember, kType, kConstant, kComponent, kForm };
Group GroupOf(std::uint32_t id) {
    switch (id >> 24 & 0x0F) {
        case 0x04:
        case 0x0A: return Group::kCall;
        case 0x05: return id >> 28 < 3 ? Group::kVariable : id >> 28 == 3 ? Group::kMember : Group::kNone;  // 其余是 DLL 命令的参数
        case 0x01: return Group::kType;
        case 0x09: return IsClass(id) ? Group::kType : Group::kNone;
        case 0x08: return Group::kConstant;
        case 0x06: return Group::kComponent;
        case 0x02: return Group::kForm;
        default: return Group::kNone;
    }
}

// ---------------------------------------------------------------- 要改名的东西

struct Target {
    const NameChange* change;
    std::uint32_t id = 0;
    void* object = nullptr;   // 名称在对象里时是那个对象，在记录里时是记录集合
    std::uint32_t owner = 0;  // 变量、参数或成员所在的声明；子程序所在的程序集

    NameKind kind() const { return change->kind; }
    bool is_call() const { return kind() == NameKind::kSub || kind() == NameKind::kDllCommand; }
    bool is_method() const { return kind() == NameKind::kSub && IsClass(owner); }
    bool is_local() const { return kind() == NameKind::kLocal || kind() == NameKind::kParameter; }
    bool is_component() const { return kind() == NameKind::kComponent; }
    bool is_variable() const { return is_local() || kind() == NameKind::kAssemblyVar || kind() == NameKind::kGlobalVar; }
    bool in_records() const {
        return is_variable() || kind() == NameKind::kMember || kind() == NameKind::kDllParameter || kind() == NameKind::kConstant ||
               is_component();
    }
    // 在子程序里单独写出来就能指向它的写法。
    std::string expression() const { return change->new_name + (is_call() ? " ()" : ""); }
    std::string shown_old() const { return "“" + GbkToUtf8(change->old_name) + "”"; }
    std::string shown_new() const { return "“" + GbkToUtf8(change->new_name) + "”"; }
};

// IDE 界面上那一格的编号，撤销记录里也用它。
int CellOf(NameKind kind) {
    switch (kind) {
        case NameKind::kAssembly: return 580;
        case NameKind::kAssemblyVar: return 632;
        case NameKind::kSub: return 686;
        case NameKind::kParameter: return 740;
        case NameKind::kLocal: return 796;
        case NameKind::kGlobalVar: return 367;
        case NameKind::kDataType: return 261;
        case NameKind::kMember: return 313;
        case NameKind::kDllCommand: return 51;
        case NameKind::kDllParameter: return 206;
        default: return 421;
    }
}
constexpr int kDllEntryCell = 155;

// 第 index 个会显示出来的记录。没有时返回 0。
std::uint32_t RecordAt(void* records, int index) {
    std::uint32_t found = 0;
    ForEachRecord(records, [&](std::uint32_t id, std::string_view name, int i) {
        if (!name.empty() && !IsHidden(records, i) && index-- == 0) {
            found = id;
        }
    });
    return found;
}

Target Resolve(const NameChange& change) {
    Target target{&change};
    const NameKind kind = change.kind;
    // 对象表里第 index 个会显示出来的，hidden 是表示“模块带来的”那一位。
    const auto object_at = [&](std::size_t part, std::uint32_t hidden) {
        const Table table(Part(part));
        int index = change.index;
        for (std::uint32_t i = 0; i < table.count; ++i) {
            void* const object = table.object(i);
            if (!(Field<std::uint32_t>(object, 8) & hidden) && !Text(object, 0).empty() && index-- == 0) {
                target.object = object;
                target.id = table.ids[i];
                return;
            }
        }
    };
    const auto enter = [&](std::size_t offset, int index) {
        if (target.object) {
            target.owner = target.id;
            target.object = Inside(target.object, offset);
            target.id = RecordAt(target.object, index);
        }
    };
    switch (change.page.type) {
        case PageType::kCode: {
            target.id = change.page.object;
            target.object = Table(Part(kAssemblies)).find(target.id);
            if (!target.object || kind == NameKind::kAssembly) {
                break;
            }
            if (kind == NameKind::kAssemblyVar) {
                enter(0x0C, change.index);
                break;
            }
            const auto count = static_cast<int>(Field<std::uint32_t>(target.object, 0x3C) / 4);
            const std::uint32_t id = change.index < count ? Field<const std::uint32_t*>(target.object, 0x34)[change.index] : 0;
            target.owner = target.id;
            target.id = id;
            target.object = Table(Part(kSubs)).find(id);
            if (kind != NameKind::kSub) {
                enter(kind == NameKind::kParameter ? 0x38 : 0x18, change.member);
            }
            break;
        }
        case PageType::kGlobalVar:
        case PageType::kConstant:
            target.object = Part(kind == NameKind::kConstant ? kConstants : kGlobalVars);
            if (kind == NameKind::kGlobalVar) {
                target.id = RecordAt(target.object, change.index);
                break;
            }
            ForEachRecord(target.object, [&, index = change.index](std::uint32_t id, std::string_view name, int i) mutable {
                if (id >> 28 == 1 && !name.empty() && !IsHidden(target.object, i) && index-- == 0) {
                    target.id = id;
                }
            });
            break;
        case PageType::kDataType:
            object_at(kDataTypes, 2);
            if (kind == NameKind::kMember) {
                enter(0x0C, change.member);
            }
            break;
        case PageType::kDllCommand:
            object_at(kDllCommands, 4);
            if (kind == NameKind::kDllParameter) {
                enter(0x10, change.member);
            }
            break;
        case PageType::kForm: {
            void* const form = Table(Part(kForms)).find(change.page.object);
            if (!form) {
                break;
            }
            target.owner = Field<std::uint32_t>(form, kFormAssembly);
            if (kind == NameKind::kForm) {
                target.id = change.page.object;
                target.object = Inside(form, kFormName);
                break;
            }
            target.object = Inside(form, kFormRecords);
            ForEachRecord(target.object, [&](std::uint32_t id, std::string_view name, int) {
                target.id = !name.empty() && name == change.old_name ? id : target.id;
            });
            break;
        }
        default: break;
    }
    // 确认找到的就是调用者说的那一个。
    std::string name;
    if (target.id && target.object && target.in_records()) {
        ForEachRecord(target.object, [&](std::uint32_t id, std::string_view each, int) {
            if (id == target.id) {
                name = each;
            }
        });
    } else if (target.id && target.object) {
        name = Text(target.object, 0);
    }
    if (name != change.old_name) {
        target.id = 0;
    }
    return target;
}

// ---------------------------------------------------------------- 让 IDE 判断名称指向谁

struct Parsed {
    bool ok;
    std::string data;  // 正式语句的内容，里面用编号表示各个名称
};

// 让 IDE 检查写在 sub 里的一段代码，但不写入工程，也不提示错误。
Parsed Check(const Sub& sub, const std::string& text) {
    const ExactNames exact;
    entries::Buffer buffer;
    entries::InitBuffer(&buffer);
    bool ok = false;
    entries::WithOriginalCheck([&] {
        ok = entries::CheckText(sub.id, sub.object, 0, text.c_str(), 1, &buffer, nullptr, nullptr, 0, 0, 0, 0, 0) != 0;
    });
    Parsed parsed{ok && buffer.length > 0, {buffer.data, buffer.length}};
    entries::FreeBuffer(&buffer);
    return parsed;
}

enum class Refers { kYes, kNo, kUnclear };

// text 里的一个名称是不是指向 target。只把它所在的那一小段交给 IDE，语句的其他部分有错也不影响。
Refers RefersTo(const Sub& sub, const std::string& text, const std::vector<names::Token>& tokens, std::size_t index,
                const Target& target) {
    const names::Token& token = tokens[index];
    std::string probe = text.substr(token.begin, token.end - token.begin);
    if (token.before == '.') {
        // 连同前面的对象，例如“组 [i].成员”。往前找到开头：跳过成对的括号，直到不再有点。
        std::size_t first = index;
        int depth = 0;
        while (first > 0 && (depth != 0 || tokens[first].before == '.')) {
            const std::string_view gap(text.data() + tokens[first - 1].end, tokens[first].begin - tokens[first - 1].end);
            depth += static_cast<int>(std::ranges::count(gap, ']') + std::ranges::count(gap, ')')) -
                     static_cast<int>(std::ranges::count(gap, '[') + std::ranges::count(gap, '('));
            --first;
        }
        probe = text.substr(tokens[first].begin, token.end - tokens[first].begin);
    } else if (token.before) {
        probe.insert(probe.begin(), token.before);
    }
    if (token.after == '(') {
        probe += " ()";
    }
    const Parsed parsed = Check(sub, probe);
    if (!parsed.ok) {
        return Refers::kUnclear;
    }
    return parsed.data.find(Bytes(target.id)) != std::string::npos ? Refers::kYes : Refers::kNo;
}

// ---------------------------------------------------------------- 编译时每处调用实际调用谁

// 正式语句里的调用记着子程序的编号，但是编译时总按名称重新找：先找自己程序集里的，类再依次找基类，没有就取工程里最前面的，
// 不算别的类里的。写成“对象.方法 ()”“窗口.子程序 ()”的，从对象的类或窗口程序集找起；对象可能是子类的，运行时调用的是子类里同名的。
// 只有取地址的“&子程序”和指明基类的“基类.方法 ()”按编号，不受同名的影响。
struct Call {
    const Sub* from;                    // 写在哪个子程序里
    int at;                             // 在它代码里的位置，指着编号前面的那个字节
    std::uint32_t id;                   // 语句里记的编号，可能已经失效
    std::string name;                   // 转成小写的
    bool by_object;
    std::vector<std::uint32_t> places;  // 从哪些程序集或类找起，有几个时都可能
    std::vector<const Sub*> reached;    // 依次找到的，找不到的是空
};

// 一个编号现在叫什么。失效的编号没有 sub。
struct Callee {
    std::uint32_t id;
    std::string name;  // 转成小写的
    const Sub* sub;
    std::vector<std::uint32_t> places;  // 写成“对象.方法 ()”时从哪里找起
};

// 没有基类时返回 0。
std::uint32_t BaseOf(std::uint32_t assembly) {
    const Table assemblies(Part(kAssemblies));
    const void* const object = IsClass(assembly) ? assemblies.find(assembly) : nullptr;
    const std::uint32_t base = object ? Field<std::uint32_t>(object, 0x44) : 0;
    return assemblies.find(base) ? base : 0;
}
constexpr int kMaxDepth = 32;  // 最多往上找几层基类

class CallResolver {
public:
    // subs 是要考虑的子程序，按工程里的先后排列。
    explicit CallResolver(std::vector<const Sub*> subs) : subs_(std::move(subs)) {}

    const std::vector<const Sub*>& subs() const { return subs_; }

    // 每次都取子程序现在的名称，所以试改名称以后也能用。
    std::vector<const Sub*> Reach(const Call& call, const std::string& name) const {
        std::vector<const Sub*> reached;
        for (const std::uint32_t place : call.places) {
            reached.push_back(Find(place, name, call.by_object));
        }
        return reached;
    }

    // all 的代码里，对 callees 的全部调用。
    std::vector<Call> Collect(const std::vector<Sub>& all, const std::vector<Callee>& callees) const {
        constexpr char kAddressOf = 0x1E;
        constexpr char kNoObject = 0x36;
        constexpr std::uint16_t kNamedBase = 0x10;  // “基类.方法 ()”
        std::vector<Call> calls;
        for (const Sub& sub : all) {
            const std::string_view code = sub.code();
            const auto& places = Field<entries::Buffer>(sub.object, 0x80);  // 各处调用的位置
            for (std::uint32_t i = 0; i + 4 <= places.length && !code.empty(); i += 4) {
                const auto at = static_cast<std::size_t>(Field<int>(places.data, i));
                const auto found = at + 5 <= code.size() ? std::ranges::find(callees, Field<std::uint32_t>(&code[at], 1), &Callee::id)
                                                         : callees.end();
                if (found == callees.end()) {
                    continue;
                }
                const Callee& callee = *found;
                Call call{&sub, static_cast<int>(at), callee.id, callee.name, false, {}, {}};
                if (code[at] == kAddressOf) {
                    if (callee.sub) {
                        continue;
                    }
                } else {
                    if (at + 9 > code.size() ||
                        (callee.sub && IsClass(sub.owner()) && Field<std::uint16_t>(&code[at], 7) & kNamedBase)) {
                        continue;
                    }
                    std::size_t end = at + 9;  // 后面是两段文字，各有 4 字节长度，然后是对象
                    for (int skipped = 0; skipped < 2 && end + 4 <= code.size(); ++skipped) {
                        end += 4 + Field<std::uint32_t>(&code[end], 0);
                    }
                    call.by_object = end < code.size() && code[end] != kNoObject;
                }
                for (const std::uint32_t place : call.by_object ? callee.places : std::vector{sub.owner()}) {
                    call.places.push_back(place);
                    const Sub* const first = Find(place, call.name, call.by_object);
                    if (first && IsClass(place) && IsClass(first->owner())) {
                        AddDerived(place, call.places);
                    }
                }
                call.reached = Reach(call, call.name);
                calls.push_back(std::move(call));
            }
        }
        return calls;
    }

private:
    const Sub* Find(std::uint32_t place, const std::string& name, bool by_object) const {
        const auto first = [&](auto matters) {
            const auto found = std::ranges::find_if(subs_, [&](const Sub* sub) { return matters(sub->owner()) && SameName(sub->name(), name); });
            return found == subs_.end() ? nullptr : *found;
        };
        std::uint32_t from = place;
        for (int depth = 0; depth < kMaxDepth && from; ++depth, from = BaseOf(from)) {
            if (const Sub* const own = first([&](std::uint32_t owner) { return owner == from; })) {
                return own;
            }
        }
        return by_object ? nullptr : first([](std::uint32_t owner) { return !IsClass(owner); });
    }

    static void AddDerived(std::uint32_t base, std::vector<std::uint32_t>& places) {
        const Table assemblies(Part(kAssemblies));
        for (std::uint32_t i = 0; i < assemblies.count; ++i) {
            std::uint32_t from = BaseOf(assemblies.ids[i]);
            for (int depth = 0; depth < kMaxDepth && from && from != base; ++depth) {
                from = BaseOf(from);
            }
            if (from == base) {
                places.push_back(assemblies.ids[i]);
            }
        }
    }

    std::vector<const Sub*> subs_;
};

// 一处调用原来调用 before，现在变成了 after。after 可以是空。
struct Moved {
    const Call* call;
    const Sub* before;
    const Sub* after;
};

std::optional<Moved> Compare(const Call& call, const std::vector<const Sub*>& now) {
    for (std::size_t i = 0; i < now.size(); ++i) {
        if (call.reached[i] && call.reached[i] != now[i]) {  // 原来就找不到的，编译本来就不能通过
            return Moved{&call, call.reached[i], now[i]};
        }
    }
    return std::nullopt;
}

// 在哪个程序集里。
std::string OwnerText(const Sub& sub) {
    const void* const assembly = Table(Part(kAssemblies)).find(sub.owner());
    const std::string_view name = assembly ? Text(assembly, 0) : std::string_view();
    return name.empty() || name.starts_with("__") ? std::string("模块") : "“" + GbkToUtf8(name) + "”";  // 模块的在隐藏的程序集里
}

std::string PlaceText(const Sub& sub) {
    const void* const assembly = Table(Part(kAssemblies)).find(sub.owner());
    return "“" + (assembly ? GbkToUtf8(Text(assembly, 0)) + "”的“" : std::string()) + GbkToUtf8(sub.name()) + "”";
}

// 是窗口程序集里的子程序时，返回能指定它的写法，例如“窗口1._按钮1_被单击 ()”。
std::string WindowCall(const Sub& sub) {
    const void* const assembly = Table(Part(kAssemblies)).find(sub.owner());
    const void* const form = assembly ? Table(Part(kForms)).find(Field<std::uint32_t>(assembly, 0x40)) : nullptr;
    return form ? "“" + GbkToUtf8(Text(form, kFormName)) + "." + GbkToUtf8(sub.name()) + " ()”" : std::string();
}

// 这处调用在哪里、怎么写的。
std::string CallText(const Call& call) {
    const Sub& sub = *call.from;
    int index = 0;
    while (index + 1 < sub.statements() && sub.offset(index + 1) <= call.at) {
        ++index;
    }
    String shown;
    entries::GetStatementText(sub.object, sub.offset(index), shown.get());
    const std::string text = shown.text();
    constexpr std::size_t kShown = 80;
    std::size_t end = 0;
    while (end < text.size() && end < kShown) {
        end += names::CharSize(text, end);
    }
    return PlaceText(sub) + "里的“" + GbkToUtf8(std::string_view(text).substr(0, end)) + (end < text.size() ? "…" : "") + "”";
}

constexpr const char* kLookup = "有同名的子程序时，编译总是先取自己程序集里的，没有再取工程里最前面的";

// 一条还是原文、需要核对的语句。
struct Loose {
    Sub sub;
    int index;
    std::string text;
    Parsed parsed;      // 改名前 IDE 的理解
    std::string after;  // 改名后的原文
    int count = 0;
};

// ---------------------------------------------------------------- 改名

constexpr std::size_t kMaxNotes = 5;

struct Problem {
    Reason reason;
    std::string text;
};

class Renamer {
public:
    explicit Renamer(const RenameRequest& request) : request_(request) {
        for (const NameChange& change : request.changes) {
            targets_.push_back(Resolve(change));
            pairs_[Fold(change.old_name)] = change.new_name;
        }
        subs_ = AllSubs();
    }

    // 查清所有引用。不改动工程。
    void Prepare();
    // 在名称已经试改的状态下核对，统计每页改几处。
    void CheckTrial(RenameOutcome& outcome);
    // 名称换回旧的以后，说明哪些调用会换成别的子程序。不能接受时抛出 Problem。
    void JudgeCalls(RenameOutcome& outcome) const;
    // 把名称换成新的或换回旧的，不记撤销，也不刷新界面。
    void SetNames(bool renamed) const;
    // 正式改名。要放在撤销事务里。
    void Write() const;
    void AddNotes(RenameOutcome& outcome) const;
    const names::Pairs& pairs() const { return pairs_; }
    // 要不要刷新程序树。IDE 自己改名时也只在这几种情况下刷新。
    bool InTree() const {
        const NameKind kind = targets_.front().kind();
        return kind == NameKind::kAssembly || kind == NameKind::kSub || kind == NameKind::kGlobalVar || kind == NameKind::kDataType ||
               kind == NameKind::kDllCommand;
    }
    const std::vector<std::string>& unclear() const { return unclear_; }
    // 核对写入以后的每一页，并统计改了几处。
    bool Verify(RenameOutcome& outcome) const;
    // 用户正在打字的这一行会不会受影响。
    bool Touches(const std::string& line) const;

private:
    // 这些子程序里才可能直接写出 target 的名称。
    std::vector<Sub> ScopeOf(const Target& target) const;
    void FindLoose();
    void FindLost(const Target& target);
    void FindCalls();
    void CompareCalls();
    void CheckDuplicate(const Target& target) const;
    void CheckMeaning(const Target& target, bool renamed) const;
    std::vector<Sub> Samples(const Target& target) const;
    bool Uses(const Sub& sub, const Target& target) const;
    bool Affected(PageId page) const;
    bool Unique(const Target& target) const;

    const RenameRequest& request_;
    std::vector<Target> targets_;
    std::vector<Sub> subs_;
    names::Pairs pairs_;
    std::vector<Loose> loose_;
    std::vector<Lost> lost_;             // 名称要跟着改的失效编号
    std::vector<std::string> unclear_;
    bool fills_entry_ = false;  // 要给 DLL 命令补上“库中对应命令名”
    std::optional<CallResolver> resolver_;  // 叫旧名称或新名称的子程序，包括要改名的。只有它自己时是空的
    std::vector<Call> calls_;               // 对这些子程序的调用，以及改名前实际调用谁
    std::vector<Moved> moved_;              // 改名后会换成别的子程序的调用
};

std::vector<Sub> Renamer::ScopeOf(const Target& target) const {
    std::vector<Sub> scope;
    std::ranges::copy_if(subs_, std::back_inserter(scope), [&](const Sub& sub) {
        if (target.is_local()) {
            return sub.id == target.owner;
        }
        return !(target.kind() == NameKind::kAssemblyVar || target.is_method() || target.is_component()) ||
               sub.owner() == target.owner;
    });
    return scope;
}

void Renamer::FindLoose() {
    std::set<std::string> new_names;
    for (const NameChange& change : request_.changes) {
        new_names.insert(Fold(change.new_name));
    }
    for (const Sub& sub : subs_) {
        for (int i = 0; i < sub.statements(); ++i) {
            const std::string text(sub.loose(i));
            if (text.empty()) {
                continue;
            }
            const std::vector<names::Token> tokens = names::Tokens(text);
            const auto name_of = [&](const names::Token& token) { return Fold(text.substr(token.begin, token.end - token.begin)); };
            if (std::ranges::none_of(tokens, [&](const names::Token& token) {
                    return pairs_.contains(name_of(token)) || new_names.contains(name_of(token));
                })) {
                continue;
            }
            Loose loose{sub, i, text, Check(sub, text), {}, 0};
            std::size_t copied = 0;
            bool unclear = false;
            for (std::size_t k = 0; k < tokens.size(); ++k) {
                for (const Target& target : targets_) {
                    if (name_of(tokens[k]) != Fold(target.change->old_name)) {
                        continue;
                    }
                    Refers refers = RefersTo(sub, text, tokens, k, target);
                    if (refers == Refers::kUnclear && loose.parsed.ok) {
                        // 语句没有错，只是这一小段不能单独写。类名只在“类名.方法 ()”里出现，是它；别的不是。
                        refers = target.kind() == NameKind::kAssembly && tokens[k].after == '.' ? Refers::kYes : Refers::kNo;
                    }
                    unclear = unclear || refers == Refers::kUnclear;
                    if (refers == Refers::kYes) {
                        loose.after.append(text, copied, tokens[k].begin - copied).append(target.change->new_name);
                        copied = tokens[k].end;
                        ++loose.count;
                        break;
                    }
                }
            }
            loose.after.append(text, copied);
            if (unclear) {
                unclear_.push_back(PlaceText(sub) + "：" + GbkToUtf8(text));
            }
            loose_.push_back(std::move(loose));
        }
    }
}

// 整个工程里，同类的东西只有它叫这个名称。
bool Renamer::Unique(const Target& target) const {
    const std::string name = Fold(target.change->old_name);
    int count = 0;
    const auto add = [&](void* records) { count += CountName(records, name); };
    if (target.is_call()) {
        count += static_cast<int>(std::ranges::count_if(subs_, [&](const Sub& sub) { return SameName(sub.name(), name); }));
        const Table commands(Part(kDllCommands));
        for (std::uint32_t i = 0; i < commands.count; ++i) {
            count += SameName(Text(commands.object(i), 0), name);
        }
    } else if (target.is_variable()) {
        add(Part(kGlobalVars));
        const Table assemblies(Part(kAssemblies));
        for (std::uint32_t i = 0; i < assemblies.count; ++i) {
            add(Inside(assemblies.object(i), 0x0C));
        }
        for (const Sub& sub : subs_) {
            add(Inside(sub.object, 0x18));
            add(Inside(sub.object, 0x38));
        }
    } else {
        const Table types(Part(kDataTypes));
        for (std::uint32_t i = 0; i < types.count; ++i) {
            add(Inside(types.object(i), 0x0C));
        }
    }
    return count == 1;
}

// 声明被整个换掉过的，别处的引用还是旧编号。找出其中指向 target 的。
void Renamer::FindLost(const Target& target) {
    if (GroupOf(target.id) == Group::kNone) {
        return;  // 程序集和 DLL 命令的参数，代码里不会引用
    }
    const std::string name = Fold(target.change->old_name);
    std::vector<Lost> candidates;
    for (Lost& lost : LostNames()) {
        if (lost.id != target.id && GroupOf(lost.id) == GroupOf(target.id) && Fold(lost.name) == name && !IsBack(lost.id)) {
            candidates.push_back(std::move(lost));
        }
    }
    // 数据类型和常量的名称在整个工程里不会重复，不用再判断。
    const bool certain = GroupOf(target.id) == Group::kType || GroupOf(target.id) == Group::kConstant;
    const bool unique = !certain && !target.is_local() && Unique(target);
    for (Lost& lost : candidates) {
        const std::string bytes = Bytes(lost.id);
        int yes = 0;
        int no = 0;
        std::string other;
        for (const Sub& sub : subs_) {
            if (certain || !sub.uses(bytes)) {
                continue;
            }
            if (unique && (target.kind() != NameKind::kAssemblyVar || sub.owner() == target.owner)) {
                ++yes;
                continue;
            }
            for (int i = 0; i < sub.statements(); ++i) {
                const std::string_view data(sub.data(i), static_cast<std::size_t>(entries::GetStatementSize(sub.data(i))));
                if (data.find(bytes) == std::string_view::npos) {
                    continue;
                }
                String shown;
                entries::GetStatementText(sub.object, sub.offset(i), shown.get());
                std::string text = shown.text();
                if (text.starts_with("' ")) {  // 被屏蔽的
                    text.erase(0, 2);
                }
                const std::vector<names::Token> tokens = names::Tokens(text);
                for (std::size_t k = 0; k < tokens.size(); ++k) {
                    if (Fold(text.substr(tokens[k].begin, tokens[k].end - tokens[k].begin)) != name) {
                        continue;
                    }
                    const Refers refers = RefersTo(sub, text, tokens, k, target);
                    yes += refers == Refers::kYes;
                    if (refers == Refers::kNo) {
                        ++no;
                        other = PlaceText(sub);
                    }
                }
            }
        }
        if (yes > 0 && no > 0) {
            throw Problem{Reason::kUnsupported, "有几处" + target.shown_old() + "的写法一样，指向的却不是同一个东西，例如" + other +
                                                    "。请先编译一次再改名，没有修改"};
        }
        if (certain || yes > 0) {
            lost_.push_back(std::move(lost));
        }
    }
}

// 挑几个有代表性的子程序，用来试 target 的名称指向谁。除了参数和局部变量，同一个程序集里各个子程序能用到的东西都一样；
// 不同的程序集之间，只有窗口组件和类自己的方法不一样。
std::vector<Sub> Renamer::Samples(const Target& target) const {
    std::vector<Sub> samples;
    std::set<std::uint32_t> assemblies;
    bool plain = false;
    for (const Sub& sub : ScopeOf(target)) {
        const std::uint32_t assembly = sub.owner();
        const bool outside = target.is_call() && !target.is_method();  // 类里可能有同名的方法，没有用到它就不要紧
        const bool own = outside ? IsClass(assembly) && Uses(sub, target) : assembly >> 28 == 1;
        if ((own || (!plain && !(outside && IsClass(assembly)))) && assemblies.insert(assembly).second) {
            plain = plain || !own;
            samples.push_back(sub);
        }
    }
    return samples;
}

// 新名称在用得到它的地方，改名前应当什么都不是，改名后应当正好指向它。这样既不会挡住别的东西，也不会被别的东西挡住。
void Renamer::CheckMeaning(const Target& target, bool renamed) const {
    if (!target.is_variable() && !target.is_call() && !target.is_component()) {
        return;
    }
    const std::string name = Fold(target.change->new_name);
    // 别的窗口也有同名的事件子程序时，还是原文的语句编译时 IDE 会弹框问是哪一个。正式语句见 CompareCalls。
    if (target.kind() == NameKind::kSub && std::ranges::any_of(subs_, [&](const Sub& sub) {
            return AreEventTwins(sub.owner(), target.owner, target.change->new_name) && SameName(sub.name(), name);
        })) {
        const auto called = std::ranges::find_if(loose_, [](const Loose& loose) { return loose.count > 0; });
        if (called == loose_.end()) {
            return;
        }
        throw Problem{Reason::kUnsupported, PlaceText(called->sub) + "里直接调用了" + target.shown_old() + "，而别的窗口也有" + target.shown_new() +
                                                "，编译时分不清是哪一个，没有修改。请先编译一次再改，或者换一个名称"};
    }
    const auto fail = [&](const Sub& sub, const std::string& what) {
        throw Problem{Reason::kUnsupported, "在" + PlaceText(sub) + "里，" + target.shown_new() + what + "，没有修改。请换一个名称"};
    };
    if (!renamed) {
        // 前后都有空格时，解析器把这些当成运算符。
        for (const wchar_t* const word : {L"且", L"或", L"and", L"or", L"mod", L"qie", L"que", L"huo"}) {
            if (name == ToGbk(word)) {
                throw Problem{Reason::kUnsupported, "名称" + target.shown_new() + "是运算符，没有修改。请换一个名称"};
            }
        }
        if (target.is_variable() || target.is_component()) {
            for (const Sub& sub : ScopeOf(target)) {
                if (target.is_component() && !Uses(sub, target)) {
                    continue;  // 局部变量挡住了组件，但它没有用到这个组件，不要紧
                }
                if (CountName(Inside(sub.object, 0x38), name, target.id) + CountName(Inside(sub.object, 0x18), name, target.id) > 0) {
                    fail(sub, "已经是参数或局部变量的名称");
                }
            }
        }
        if (target.is_call() && !target.is_method()) {
            return;  // CheckDuplicate 会查，而且找不到的命令 IDE 要查几毫秒
        }
    }
    for (const Sub& sub : Samples(target)) {
        const Parsed parsed = Check(sub, target.expression());
        const bool reaches = parsed.data.find(Bytes(target.id)) != std::string::npos;
        if (renamed ? !reaches : parsed.ok && !reaches) {
            fail(sub, "已经有别的含义：是关键字、命令，或者有同名的变量、子程序、窗口组件");
        }
    }
}

// 子程序的代码里有没有用到 target，包括用旧编号引用的。
bool Renamer::Uses(const Sub& sub, const Target& target) const {
    return sub.uses(Bytes(target.id)) || std::ranges::any_of(lost_, [&](const Lost& lost) {
               return SameName(lost.name, Fold(target.change->old_name)) && sub.uses(Bytes(lost.id));
           }) || std::ranges::any_of(loose_, [&](const Loose& loose) { return loose.sub.id == sub.id && loose.count > 0; });
}

void Renamer::Prepare() {
    for (const Target& target : targets_) {
        const NameChange& change = *target.change;
        if (!target.id) {
            throw Problem{Reason::kChanged, "要改名的声明已经变了，没有修改"};
        }
        if (!entries::IsValidName(change.new_name.c_str(), nullptr, 0, 0, 0, 0)) {
            throw Problem{Reason::kUnsupported, "名称" + target.shown_new() + "不合法，易语言不接受，没有修改"};
        }
    }
    FindLoose();
    for (const Target& target : targets_) {
        fills_entry_ = fills_entry_ || (target.kind() == NameKind::kDllCommand && request_.keep_dll_entry && Text(target.object, 0x34).empty());
        FindLost(target);
        CheckMeaning(target, false);
    }
    FindCalls();
}

// 有别的子程序叫旧名称或新名称时，找出对它们的全部调用，记下现在实际调用谁。
void Renamer::FindCalls() {
    const Target& target = targets_.front();
    if (target.kind() != NameKind::kSub) {
        return;  // 别的东西，正式语句里都按编号
    }
    const std::string old_name = Fold(target.change->old_name);
    const std::string new_name = Fold(target.change->new_name);
    std::vector<const Sub*> named;
    for (const Sub& sub : subs_) {
        if (SameName(sub.name(), old_name) || SameName(sub.name(), new_name)) {
            named.push_back(&sub);
        }
    }
    if (named.size() < 2) {
        return;  // 只有它自己
    }
    std::vector<Callee> callees;
    for (const Sub* const sub : named) {
        callees.push_back({sub->id, Fold(sub->name()), sub, {sub->owner()}});
    }
    for (const Lost& lost : LostNames()) {
        const std::string name = Fold(lost.name);
        if (GroupOf(lost.id) != Group::kCall || (name != old_name && name != new_name) || IsBack(lost.id)) {
            continue;
        }
        const bool own = std::ranges::any_of(lost_, [&](const Lost& each) { return each.id == lost.id; });
        Callee callee{lost.id, name, nullptr, {}};
        for (const Sub* const sub : named) {
            if ((sub->id == target.id) == own && SameName(sub->name(), name)) {
                callee.places.push_back(sub->owner());
            }
        }
        callees.push_back(std::move(callee));
    }
    resolver_.emplace(std::move(named));
    calls_ = resolver_->Collect(subs_, callees);
}

// 名称已经试改，看哪些调用换成了别的子程序。
void Renamer::CompareCalls() {
    if (calls_.empty()) {
        return;
    }
    const Target& target = targets_.front();
    const std::string new_name = Fold(target.change->new_name);
    std::vector<const Sub*> last = resolver_->subs();
    const auto own = std::ranges::find(last, target.id, &Sub::id);
    std::rotate(own, own + 1, last.end());
    const CallResolver moved_last(std::move(last));
    for (const Call& call : calls_) {
        const bool renamed = call.id == target.id || std::ranges::any_of(lost_, [&](const Lost& lost) { return lost.id == call.id; });
        const std::string& name = renamed ? new_name : call.name;
        std::optional<Moved> moved = Compare(call, resolver_->Reach(call, name));
        if (!moved && request_.moves_last) {
            moved = Compare(call, moved_last.Reach(call, name));
        }
        if (moved) {
            moved_.push_back(*moved);
        }
    }
}

void Renamer::JudgeCalls(RenameOutcome& outcome) const {
    const Target& target = targets_.front();
    const auto refused = std::ranges::find_if(moved_, [&](const Moved& moved) {
        // 以前因为同名调用了别的，改名后正好是语句里记着的那一个。类的方法本来就会互相代替，不算。
        const bool repaired = moved.after && moved.after->id == moved.call->id && !IsClass(moved.after->owner());
        return !repaired || !request_.shows_notes;
    });
    if (refused == moved_.end()) {
        for (const Moved& moved : moved_) {
            if (outcome.notes.size() == kMaxNotes) {
                break;
            }
            outcome.notes.push_back(CallText(*moved.call) + "以前因为有同名的，编译时调用的是" + OwnerText(*moved.before) + "里的，改名后调用" +
                                    OwnerText(*moved.after) + "里的");
        }
        return;
    }
    const bool in_class = IsClass(refused->before->owner());
    const std::string new_name = Fold(target.change->new_name);
    const bool taken = std::ranges::any_of(resolver_->subs(), [&](const Sub* sub) { return sub->id != target.id && SameName(sub->name(), new_name); });
    std::string text = CallText(*refused->call) + "调用的是" + OwnerText(*refused->before) + "里的，改名后" +
                       (refused->after ? "会变成调用" + OwnerText(*refused->after) + "里的" : std::string("就找不到了")) + "：";
    text += in_class ? "类的方法靠名称互相代替，对象是子类的时，调用的是子类里同名的" : kLookup;
    text += (moved_.size() > 1 ? "。会变的调用共 " + std::to_string(moved_.size()) + " 处" : "") + "。没有修改。";
    if (in_class) {
        text += taken ? "请换一个名称" : "请用 edit_page 把这几个同名的方法和调用它们的地方一起改";
    } else {
        const std::string window = WindowCall(*refused->before);
        text += taken ? "请换一个名称，或者先改掉这处调用" : "请先给另外几个同名的改名，或者先改掉这处调用";
        text += window.empty() ? "" : "，例如写成" + window + "，就总是调用这个窗口里的";
    }
    throw Problem{Reason::kUnsupported, text};
}

void Renamer::SetNames(bool renamed) const {
    for (const Target& target : targets_) {
        const std::string& name = renamed ? target.change->new_name : target.change->old_name;
        if (target.in_records()) {
            entries::SetRecordName(target.object, target.id, name.c_str());
        } else {
            entries::AssignString(target.object, String(name).get());
        }
    }
    for (const Lost& lost : lost_) {
        const std::string& name = renamed ? pairs_.at(Fold(lost.name)) : lost.name;
        entries::SetLostNameQuietly(Part(kLostNames), lost.id, name.c_str());
    }
}

// 名称已经试改，和它冲突的一定是别的东西。
void Renamer::CheckDuplicate(const Target& target) const {
    const std::string name = Fold(target.change->new_name);
    const auto fail = [&](const std::string& what) {
        throw Problem{Reason::kUnsupported, "已经有同名的" + what + target.shown_new() + "，没有修改。请换一个名称"};
    };
    const auto in_records = [&](void* records, const char* what) {
        if (CountName(records, name, target.id) > 0) {
            fail(what);
        }
    };
    const auto in_table = [&](std::size_t part, std::size_t offset, const char* what, auto matters) {
        const Table table(Part(part));
        for (std::uint32_t i = 0; i < table.count; ++i) {
            if (table.ids[i] != target.id && matters(table.ids[i]) && SameName(Text(table.object(i), offset), name)) {
                fail(what);
            }
        }
    };
    const auto any = [](std::uint32_t) { return true; };
    switch (target.kind()) {
        case NameKind::kSub:
        case NameKind::kDllCommand:
            for (const Sub& sub : subs_) {
                const bool same_scope = target.is_method() ? sub.owner() == target.owner : !IsClass(sub.owner());
                if (sub.id != target.id && same_scope && SameName(sub.name(), name) &&
                    !AreEventTwins(sub.owner(), target.owner, target.change->new_name)) {
                    fail(target.is_method() ? "方法" : "子程序");
                }
            }
            if (!target.is_method()) {
                in_table(kDllCommands, 0, "DLL 命令", any);
            }
            break;
        case NameKind::kParameter:
        case NameKind::kLocal: break;  // CheckMeaning 查过了
        case NameKind::kAssembly:
            in_table(kAssemblies, 0, "程序集或类", any);
            in_table(kForms, 0x0C, "窗口", any);
            if (IsClass(target.id)) {
                in_table(kDataTypes, 0, "数据类型", any);
            }
            break;
        case NameKind::kDataType:
            in_table(kDataTypes, 0, "数据类型", any);
            in_table(kAssemblies, 0, "类", IsClass);
            break;
        case NameKind::kAssemblyVar: in_records(target.object, "程序集变量"); break;
        case NameKind::kGlobalVar: {
            in_records(target.object, "全局变量");
            const Table assemblies(Part(kAssemblies));
            for (std::uint32_t i = 0; i < assemblies.count; ++i) {
                in_records(Inside(assemblies.object(i), 0x0C), "程序集变量");
            }
            break;
        }
        case NameKind::kMember: in_records(target.object, "成员"); break;
        case NameKind::kDllParameter: in_records(target.object, "参数"); break;
        case NameKind::kConstant: in_records(target.object, "常量、图片或声音"); break;
        case NameKind::kComponent: in_records(target.object, "组件或菜单"); break;
        case NameKind::kForm:
            in_table(kForms, kFormName, "窗口", any);
            in_table(kAssemblies, 0, "程序集或类", any);
            break;
    }
}

void Renamer::CheckTrial(RenameOutcome& outcome) {
    for (const Target& target : targets_) {
        CheckDuplicate(target);
        CheckMeaning(target, true);
    }
    CompareCalls();
    for (const Loose& loose : loose_) {
        if (loose.parsed.ok && Check(loose.sub, loose.after).data != loose.parsed.data) {
            throw Problem{Reason::kUnsupported, PlaceText(loose.sub) + "里的“" + GbkToUtf8(loose.text) +
                                                    "”改名后意思会变，新名称可能和别的东西重复，没有修改。请换一个名称"};
        }
    }
    if (!request_.dry_run) {
        return;  // 写入以后再统计和核对
    }
    for (std::size_t i = 0; i < request_.pages.size(); ++i) {
        const RenamePage& page = request_.pages[i];
        std::string text = page.text;
        const std::optional<int> count = !Affected(page.id) || FormatPage(page.id, text)
                                             ? names::CountRenamed(page.text, text, pairs_) : std::nullopt;
        if (!count) {
            throw Problem{Reason::kChanged, "页面的内容和读取时不同，没有修改"};
        }
        outcome.counts[i] = *count;
        for (const Loose& loose : loose_) {
            outcome.counts[i] += page.id == PageId{PageType::kCode, loose.sub.owner()} ? loose.count : 0;
        }
    }
}

// 这一页的文字会不会变。
bool Renamer::Affected(PageId page) const {
    if (page.type != PageType::kCode || page == targets_.front().change->page) {
        return true;
    }
    return std::ranges::any_of(targets_, [&](const Target& target) {
        const bool in_declarations = GroupOf(target.id) == Group::kType;  // 数据类型写在变量的声明里
        return in_declarations || std::ranges::any_of(subs_, [&](const Sub& sub) { return sub.owner() == page.object && Uses(sub, target); });
    });
}

void Renamer::Write() const {
    for (const Target& target : targets_) {
        String name(target.change->new_name);
        if (target.is_component() || target.kind() == NameKind::kForm) {
            const int saved = std::exchange(At<int>(kRenameEventSubs), 0);  // 事件子程序由调用者另外改，那样引用也会更新
            const std::uint32_t form_id = target.change->page.object;
            SetFormName(Table(Part(kForms)).find(form_id), form_id, target.is_component() ? target.id : 0, name.get(), 0);
            At<int>(kRenameEventSubs) = saved;
            continue;
        }
        const int cell = CellOf(target.kind());
        if (fills_entry_) {
            entries::SetObjectName(kDllEntryCell, target.object, target.id, String(target.change->old_name).get());
        }
        if (target.in_records() && target.kind() != NameKind::kConstant) {
            entries::SetVarName(cell, target.object, target.owner, target.id, name.get());
        } else {
            entries::SetObjectName(cell, target.object, target.id, name.get());
        }
    }
    const void* place[24]{};  // 见 SetLostName
    place[3] = place[23] = kProject;
    for (const Lost& lost : lost_) {
        entries::SetLostName(place, lost.id, pairs_.at(Fold(lost.name)).c_str());
    }
    for (const Loose& loose : loose_) {
        if (loose.count == 0) {
            continue;
        }
        const char* const old = loose.sub.data(loose.index);
        std::string data(old, static_cast<std::size_t>(entries::GetStatementSize(old)));
        const auto size = static_cast<std::uint32_t>(loose.after.size() + 1);
        data.replace(13, loose.text.size(), loose.after);
        std::memcpy(&data[9], &size, sizeof(size));
        ReplaceData(loose.sub, loose.sub.offset(loose.index), data);
    }
}

bool Renamer::Verify(RenameOutcome& outcome) const {
    for (const Loose& loose : loose_) {
        if (loose.sub.loose(loose.index) != loose.after) {
            return false;
        }
    }
    for (std::size_t i = 0; i < request_.pages.size(); ++i) {
        const RenamePage& page = request_.pages[i];
        if (!Affected(page.id)) {
            continue;
        }
        if (!FormatPage(page.id, outcome.texts[i])) {
            return false;
        }
        // 补上“库中对应命令名”以后，DLL 命令那一行会多出内容，不能逐字核对。
        const bool filled = fills_entry_ && page.id == targets_.front().change->page;
        const std::optional<int> count = filled ? 1 : names::CountRenamed(page.text, outcome.texts[i], pairs_);
        if (!count) {
            return false;
        }
        outcome.counts[i] = *count;
    }
    return true;
}

bool Renamer::Touches(const std::string& line) const {
    return std::ranges::any_of(names::Tokens(line), [&](const names::Token& token) {
        return pairs_.contains(Fold(line.substr(token.begin, token.end - token.begin)));
    });
}

void Renamer::AddNotes(RenameOutcome& outcome) const {
    for (const Target& target : targets_) {
        const std::string& old_name = target.change->old_name;
        const std::string& new_name = target.change->new_name;
        if (target.kind() == NameKind::kDllCommand && Text(target.object, 0x34).empty()) {
            outcome.notes.push_back(request_.keep_dll_entry
                                        ? "它没有写“库中对应命令名”，原来用的是命令自己的名称，已经补上" + target.shown_old() + "，否则运行时找不到"
                                        : "它没有写“库中对应命令名”，会按新名称" + target.shown_new() + "到 DLL 里找命令，运行时可能找不到");
        }
        if (target.kind() != NameKind::kSub) {
            continue;
        }
        for (const wchar_t* const system : {L"_启动子程序", L"_初始化", L"_销毁"}) {
            if (old_name == ToGbk(system)) {
                outcome.notes.push_back(target.shown_old() + "由系统按名称调用，改名后不会再被自动调用");
            }
        }
        void* const assembly = Table(Part(kAssemblies)).find(target.owner);
        void* const form = Table(Part(kForms)).find(Field<std::uint32_t>(assembly, 0x40));
        if (form) {
            // 事件子程序叫“_组件名_事件名”，IDE 编译时按名称和组件对应，手动改名也会断开。
            std::vector<std::string> owners = {std::string(Text(form, 0x0C))};
            ForEachRecord(Inside(form, 0x14), [&](std::uint32_t, std::string_view name, int) { owners.emplace_back(name); });
            for (const std::string& owner : owners) {
                const std::string prefix = "_" + owner + "_";
                if (owner.empty() || old_name.starts_with(prefix) == new_name.starts_with(prefix)) {
                    continue;
                }
                outcome.notes.push_back(old_name.starts_with(prefix)
                                            ? target.shown_old() + "是“" + GbkToUtf8(owner) + "”的事件子程序，靠名称对应，改名后事件不再触发它"
                                            : target.shown_new() + "符合“" + GbkToUtf8(owner) + "”的事件子程序的写法，可能会被事件触发");
            }
        }
        if (!target.is_method()) {
            continue;
        }
        // 子类里的同名方法会代替基类的，靠名称对应。
        const Table assemblies(Part(kAssemblies));
        const auto derives = [&](std::uint32_t from, std::uint32_t base) {
            for (int depth = 0; depth < 32 && from; ++depth) {
                const void* object = assemblies.find(from);
                from = object ? Field<std::uint32_t>(object, 0x44) : 0;
                if (from == base) {
                    return true;
                }
            }
            return false;
        };
        for (const Sub& sub : subs_) {
            const bool was_same = SameName(sub.name(), Fold(old_name));
            const bool is_same = SameName(sub.name(), Fold(new_name));
            if (sub.id != target.id && IsClass(sub.owner()) && was_same != is_same && sub.owner() != target.owner &&
                (derives(sub.owner(), target.owner) || derives(target.owner, sub.owner()))) {
                outcome.notes.push_back(PlaceText(sub) + (was_same ? "是基类或子类里的同名方法，靠名称互相代替，改名后不再是同一个"
                                                                   : "是基类或子类里的方法，改名后和它同名，会互相代替"));
            }
        }
    }
}

// ---------------------------------------------------------------- 写入代码以后

// 毫秒。期间 IDE 没有响应，超过了就留着剩下的原文，编译时再检查。检查一条要不到 1 毫秒，子程序越多越慢。
constexpr ULONGLONG kCheckLimit = 2000;
constexpr ULONGLONG kWasteLimit = 300;  // 其中检查不通过的最多花这么久

struct LibraryList {
    const LIB_INFO* const* list;
    int count;
};

// 加载了的支持库，第一个是核心库。
LibraryList LoadedLibraries() {
    const int count = static_cast<int>(At<std::uint32_t>(0x675B88) / sizeof(void*));
    return {count ? At<const LIB_INFO* const*>(0x675B68) : nullptr, count};
}

// 支持库里的中文名或英文名是不是 folded。
bool IsNamed(const char* chinese, const char* english, const std::string& folded) {
    const auto same = [&](const char* name) {
        return reinterpret_cast<std::uintptr_t>(name) >= 0x10000 && strnlen(name, folded.size() + 1) == folded.size() &&
               Fold(name) == folded;
    };
    return same(chinese) || same(english);
}

class Binder {
public:
    explicit Binder(const BindRequest& request) : request_(request), subs_(AllSubs()) {}
    BindResult Run();

private:
    struct Used {
        std::string name;  // 转成小写的
        Sub sub;           // 在哪个子程序里用到
        bool is_constant;
        bool is_new;       // 不是用到，是新加的子程序
        bool is_address;   // 写成“&名称”
    };

    void MoveReferences() const;
    void ResolveTypes();
    void CheckAt(const Sub& sub, int offset);
    bool IsMissing(const Sub& sub, const std::string& name);
    void Use(const Used& used);
    std::string SubNote(const Used& used) const;
    std::string ConstantNote(const Used& used) const;
    void NoteMoved();

    const BindRequest& request_;
    const std::vector<Sub> subs_;
    BindResult result_;
    std::map<std::pair<std::uint32_t, std::string>, bool> missing_;  // （程序集，命令名）→ 找不到。查一次要几毫秒
    const ULONGLONG begun_ = GetTickCount64();
    ULONGLONG wasted_ = 0;
    std::vector<std::pair<std::uint32_t, int>> carets_ = request_.carets;
    std::optional<InheritedMethods> methods_;  // 用到时才有
    std::vector<Used> used_;  // 同一个程序集里相同的名称只记一次
};

// 引用了被换掉的声明的语句，旧编号改成新编号。长度不变，所以整块屏蔽的代码里也可以改。
void Binder::MoveReferences() const {
    const auto is_call = [](const auto& each) { return GroupOf(each.first) == Group::kCall; };
    const auto calls = std::ranges::count_if(request_.replaced, is_call);
    const bool variables = calls < static_cast<std::ptrdiff_t>(request_.replaced.size());
    for (const Sub& sub : subs_) {
        const std::string_view code = calls || variables ? sub.code() : std::string_view();
        std::map<std::size_t, std::uint32_t> changes;  // 编号在代码里的位置 → 新编号
        const auto look = [&](std::size_t at) {
            const auto found = at + 4 <= code.size() ? request_.replaced.find(Field<std::uint32_t>(&code[at], 0))
                                                     : request_.replaced.end();
            if (found != request_.replaced.end()) {
                changes[at] = found->second;
            }
        };
        if (calls && !code.empty()) {
            // 各处调用的位置，指着编号前面的那个字节。取地址的“&子程序”也在里面。
            const auto& places = Field<entries::Buffer>(sub.object, 0x80);
            for (std::uint32_t i = 0; i + 4 <= places.length; i += 4) {
                look(static_cast<std::size_t>(Field<int>(places.data, i)) + 1);
            }
        }
        if (variables) {
            constexpr char kVariable = 0x38;  // 后面跟着变量编号。IDE 记的位置里没有数组下标用到的，所以自己找
            for (std::size_t at = code.find(kVariable); at != std::string_view::npos; at = code.find(kVariable, at + 1)) {
                look(at + 1);
            }
        }
        if (changes.empty()) {
            continue;
        }
        const std::string copy(code);
        ForEachStatement(copy, false, [&](int at, std::size_t size) {
            const auto begin = static_cast<std::size_t>(at);
            auto change = changes.lower_bound(begin);
            if (change == changes.end() || change->first >= begin + size) {
                return;
            }
            std::string data = copy.substr(begin, size);
            for (; change != changes.end() && change->first < begin + size; ++change) {
                Field<std::uint32_t>(&data[change->first - begin], 0) = change->second;
            }
            ReplaceData(sub, at, data);
        });
        // 用户可以把一条语句的参数展开成几行，上面的函数会把它们收成一行，显示就错了。
        entries::RebuildIndexes(sub.object, -1);
    }
}

// 声明里只有名称、还没有认出来的类型。粘贴全局变量、程序集变量、数据类型和 DLL 命令时，IDE 留到编译前才认；
// 子程序的参数和变量，类型写进来的时候还没有这个类型，也是这样。那时同名的有几个同样会弹框。
void Binder::ResolveTypes() {
    struct Unknown {
        int cell;
        void* object;  // 记录集合，或者有返回类型的声明
        std::uint32_t owner;
        std::uint32_t id;  // 是返回类型时为 0
        std::uint32_t type;
    };
    std::vector<Unknown> unknown;
    const auto typing = [&](PageType type, std::uint32_t object) { return request_.typing == PageId{type, object}; };
    const auto look = [&](int cell, void* object, std::size_t offset, std::uint32_t owner) {
        void* const records = Inside(object, offset);
        const int count = RecordCount(records);
        const auto* const data = Field<const std::uint32_t*>(records, 0x10);
        for (int i = 0; i < count; ++i) {
            const auto* const record = reinterpret_cast<const std::byte*>(data + 2 * count) + data[count + i] + 4;
            constexpr std::uint16_t kNameOnly = 0x80;
            if (Field<std::uint16_t>(record, 4) & kNameOnly) {
                unknown.push_back({cell, records, owner, data[i], Field<std::uint32_t>(record, 0)});
            }
        }
    };
    constexpr int kSubReturn = 687;
    constexpr int kDllReturn = 52;
    for (const Sub& sub : subs_) {
        if (typing(PageType::kCode, sub.owner())) {
            continue;
        }
        if (Field<std::uint32_t>(sub.object, 0x10) & 0x40) {
            unknown.push_back({kSubReturn, sub.object, sub.id, 0, Field<std::uint32_t>(sub.object, 0x14)});
        }
        look(741, sub.object, 0x38, sub.id);
        look(797, sub.object, 0x18, sub.id);
    }
    const Table commands(Part(kDllCommands));
    for (std::uint32_t i = 0; i < commands.count && !typing(PageType::kDllCommand, 0); ++i) {
        void* const command = commands.object(i);
        if (Field<std::uint32_t>(command, 0x08) & 1) {
            unknown.push_back({kDllReturn, command, commands.ids[i], 0, Field<std::uint32_t>(command, 0x0C)});
        }
        look(207, command, 0x10, commands.ids[i]);
    }
    const Table types(Part(kDataTypes));
    for (std::uint32_t i = 0; i < types.count && !typing(PageType::kDataType, 0); ++i) {
        look(314, types.object(i), 0x0C, types.ids[i]);
    }
    const Table assemblies(Part(kAssemblies));
    for (std::uint32_t i = 0; i < assemblies.count; ++i) {
        if (!typing(PageType::kCode, assemblies.ids[i])) {
            look(633, assemblies.object(i), 0x0C, assemblies.ids[i]);
        }
    }
    if (!typing(PageType::kGlobalVar, 0)) {
        look(368, kProject, kGlobalVars, 0);
    }
    if (unknown.empty()) {
        return;
    }
    std::map<std::uint32_t, std::string> names;
    for (Lost& lost : LostNames()) {
        names[lost.id] = std::move(lost.name);
    }
    std::map<std::string, std::uint32_t> found;
    for (const Unknown& each : unknown) {
        const std::string& name = names[each.type];
        const auto [type, added] = found.insert({name, 0});
        if (added && !name.empty()) {
            type->second = entries::FindType(kProject, name.c_str(), 0, 1, 0, 1);
        }
        if (!type->second && !name.empty()) {
            continue;  // 这个类型还没写
        }
        if (each.id) {
            entries::SetVarType(each.cell, each.object, each.owner, each.id, type->second, 0);
        } else {
            entries::SetReturnType(each.cell, each.object, each.owner, type->second, 0);
        }
        ++result_.checked;  // 写成“int”的会显示成“整数型”
    }
}

void Binder::Use(const Used& used) {
    if (std::ranges::none_of(used_, [&](const Used& each) {
            return each.name == used.name && each.is_constant == used.is_constant && each.is_address == used.is_address &&
                   each.sub.owner() == used.sub.owner();
        })) {
        used_.push_back(used);
    }
}

bool Binder::IsMissing(const Sub& sub, const std::string& name) {
    const auto [found, added] = missing_.insert({{sub.owner(), Fold(name)}, false});
    if (added) {
        found->second = !Check(sub, name + " ()").ok;
    }
    return found->second;
}

// 语句里有没有“对象.方法 ()”，方法正好是某个类的。
bool CallsMethod(const std::vector<Sub>& subs, const std::string& text) {
    return std::ranges::any_of(names::Tokens(text), [&](const names::Token& token) {
        const std::string name = token.before == '.' && token.after == '(' ? Fold(text.substr(token.begin, token.end - token.begin)) : std::string();
        return !name.empty() && std::ranges::any_of(subs, [&](const Sub& sub) { return IsClass(sub.owner()) && SameName(sub.name(), name); });
    });
}

// 检查一条还是原文的语句，通过就变成正式语句。
void Binder::CheckAt(const Sub& sub, int offset) {
    const std::string text(sub.loose_at(offset));
    const auto flags = [&] { return Field<std::uint16_t>(sub.code().data() + offset, 7); };
    constexpr std::uint16_t kMasked = 0x28;  // 单条屏蔽和整块屏蔽
    if (text.empty() || flags() & kMasked || GetTickCount64() - begun_ > kCheckLimit) {
        return;
    }
    // 语句变长以后，光标所在的语句会往后移。
    struct FollowCaret {
        ~FollowCaret() {
            for (auto& [id, place] : carets) {
                place += id == sub.id && offset < place ? static_cast<int>(sub.code().size()) - size : 0;
            }
        }
        std::vector<std::pair<std::uint32_t, int>>& carets;
        const Sub& sub;
        const int offset;
        const int size = static_cast<int>(sub.code().size());
    } const follow{carets_, sub, offset};
    const std::size_t remark = names::RemarkBegin(text);
    if (text.find_first_not_of(' ') >= remark) {
        // 只有注释。IDE 会去掉单引号后面的全部空格，缩进就乱了，所以自己写，只去掉它显示时会补上的那一个。
        std::string note = text.substr(std::min(remark, text.size()));
        note.erase(0, note.starts_with('\'') ? 1 : 2);
        note.erase(0, note.starts_with(' ') ? 1 : 0);
        if (remark < text.size()) {
            note = (note.empty() ? " " : note) + '\0';  // 注释是空的时，IDE 会把整行变成空行
        }
        constexpr std::uint16_t kKept = 0x8784;  // IDE 检查时留着的标志
        std::string data = "\x6A" + Bytes(0) + "\xFF\xFF" + Bytes(flags() & kKept).substr(0, 2) + Bytes(0) +
                           Bytes(static_cast<std::uint32_t>(note.size())) + note + "\x36\x01";
        ReplaceData(sub, offset, data);
        ++result_.checked;
        return;
    }

    const std::vector<names::Token> tokens = names::Tokens(text);
    const auto name_of = [&](const names::Token& token) { return text.substr(token.begin, token.end - token.begin); };
    const auto is_call = [](const names::Token& token) { return token.after == '(' && !token.before; };
    if (wasted_ > kWasteLimit || std::ranges::any_of(tokens, [&](const names::Token& token) {
            const auto found = is_call(token) ? missing_.find({sub.owner(), Fold(name_of(token))}) : missing_.end();
            return found != missing_.end() && found->second;
        })) {
        return;
    }
    // 流程命令没写前面的点。IDE 检查时会补出整个流程，那就不是原来的内容了。
    if (sub.code()[static_cast<std::size_t>(offset)] == 0x6A && !tokens.empty() && is_call(tokens[0])) {
        const std::string name = Fold(name_of(tokens[0]));
        const LibraryList libraries = LoadedLibraries();
        for (int i = 0; libraries.count > 0 && i < libraries.list[0]->m_nCmdCount; ++i) {
            const CMD_INFO& command = libraries.list[0]->m_pBeginCmdInfo[i];
            constexpr int kLastFlow = 11;  // 1～11 依次是如果、如果真、判断和四种循环的首尾
            if (command.m_wReserved >= 1 && command.m_wReserved <= kLastFlow && IsNamed(command.m_szName, command.m_szEgName, name)) {
                return;
            }
        }
    }

    const int count = sub.statements();
    const ULONGLONG started = GetTickCount64();
    // 和编译前的检查走同一条路：没有结果缓冲区时直接写入，并记入撤销。安静方式下，不通过也不提示。
    const auto check = [&] {
        entries::WithOriginalCheck([&] {
            entries::CheckText(sub.id, sub.object, offset, text.c_str(), 1, nullptr, nullptr, nullptr, 0, 0, 0, 0, 0);
        });
    };
    check();
    if (sub.statements() == count && !sub.loose_at(offset).empty() && CallsMethod(subs_, text)) {
        if (!methods_) {
            methods_.emplace();
        }
        methods_->During(check);
    }
    result_.ok = result_.ok && sub.statements() == count;
    if (!result_.ok) {
        return;
    }
    if (!sub.loose_at(offset).empty()) {
        for (const names::Token& token : tokens) {
            if (is_call(token) && IsMissing(sub, name_of(token))) {
                break;
            }
        }
        wasted_ += GetTickCount64() - started;
        return;
    }
    ++result_.checked;
    for (const names::Token& token : tokens) {
        const bool specified = token.end < text.size() && (text[token.end] == '#' || text[token.end] == '@');
        if (token.before == '#' || token.before == '&' || (is_call(token) && !specified)) {
            Use({Fold(name_of(token)), sub, token.before == '#', false, token.before == '&'});
        }
    }
}

// 叫这个名称的子程序、DLL 命令和支持库命令一共有几个时，说明现在指的是哪一个。只有一个时返回空。
std::string Binder::SubNote(const Used& used) const {
    std::vector<const Sub*> same;  // 在 used 那里能用的同名子程序
    for (const Sub& sub : subs_) {
        if ((!IsClass(sub.owner()) || sub.owner() == used.sub.owner()) && SameName(sub.name(), used.name)) {
            same.push_back(&sub);
        }
    }
    if (same.empty() || (used.is_new && std::ranges::all_of(same, [&](const Sub* sub) {
                             return sub->id == used.sub.id || AreEventTwins(sub->owner(), used.sub.owner(), used.name);
                         }) && same.size() > 1)) {
        return {};
    }
    bool dll = false;
    const Table commands(Part(kDllCommands));
    for (std::uint32_t i = 0; i < commands.count; ++i) {
        dll = dll || SameName(Text(commands.object(i), 0), used.name);
    }
    const LIB_INFO* library = nullptr;
    const LibraryList libraries = LoadedLibraries();
    for (int i = 0; i < libraries.count && !library; ++i) {
        const LIB_INFO* const info = libraries.list[i];
        for (int k = 0; k < info->m_nCmdCount && !library; ++k) {
            const CMD_INFO& command = info->m_pBeginCmdInfo[k];
            const bool usable = command.m_shtCategory != -1 && !(command.m_wState & (CT_IS_HIDED | CT_IS_ERROR));
            library = usable && IsNamed(command.m_szName, command.m_szEgName, used.name) ? info : nullptr;
        }
    }
    if (same.size() < 2 && !dll && !library) {
        return {};
    }
    const std::string name = GbkToUtf8(same.front()->name());
    // “&名称”和“名称 ()”的规则不同，所以照原来的写法问 IDE。
    const Parsed parsed = Check(used.sub, used.is_address ? "&" + std::string(same.front()->name()) : std::string(same.front()->name()) + " ()");
    const auto found = std::ranges::find_if(same, [&](const Sub* sub) { return parsed.data.find(Bytes(sub->id)) != std::string::npos; });
    if (found == same.end()) {
        return {};
    }
    const Sub* const target = *found;
    std::string note = "“" + name + "”不止一个：";
    constexpr std::size_t kShown = 5;
    for (std::size_t i = 0; i < same.size() && i < kShown; ++i) {
        note += (i ? "、" : "") + OwnerText(*same[i]);
    }
    note += (same.size() > kShown ? "等 " + std::to_string(same.size()) + " 个程序集" : "") + "的子程序";
    note += dll ? "，DLL 命令" : "";
    note += library ? "，支持库“" + GbkToUtf8(library->m_szName) + "”的命令" : "";
    note += "。在" + OwnerText(used.sub) + "里写" + (used.is_address ? "“&" + name + "”" : std::string("它")) + "，指的是" + OwnerText(*target) + "的子程序。";
    if (used.is_address) {
        note += "取地址时不先取自己程序集里的，总是取最前面的；写好以后就固定了，以后再有同名的也不变。";
    } else if (same.size() > 1) {
        note += "编译时总按名称重新取，以前写的也一样：先取自己程序集里的，没有再取最前面的。只有窗口里的能指定，写成“窗口名." + name + " ()”。";
    }
    if (dll && !used.is_address) {
        note += "写成“" + name + "@ (…)”是 DLL 命令。";
    }
    return note + (same.size() > 1 || library ? "要用另外的，请先给子程序改名" : "");
}

std::string Binder::ConstantNote(const Used& used) const {
    const int own = CountName(Part(kConstants), used.name);
    const LibraryList libraries = LoadedLibraries();
    for (int i = 0; own > 0 && i < libraries.count; ++i) {
        const LIB_INFO& info = *libraries.list[i];
        for (int k = 0; k < info.m_nLibConstCount; ++k) {
            const LIB_CONST_INFO& constant = info.m_pLibConst[k];
            if (IsNamed(constant.m_szName, constant.m_szEgName, used.name)) {
                return "常量“#" + GbkToUtf8(used.name) + "”在工程里和支持库“" + GbkToUtf8(info.m_szName) +
                       "”里都有，现在指的是工程里的。要用支持库的，请先给工程里的改名";
            }
        }
    }
    return {};
}

// 新加的子程序和别的同名，或者换掉声明以后排到了最后，都会让以前写的调用换成别的子程序。
void Binder::NoteMoved() {
    std::map<std::uint32_t, std::uint32_t> old_ids;  // 新加的是 0
    for (const std::uint32_t id : request_.added) {
        old_ids[id] = 0;
    }
    for (const auto& [from, to] : request_.replaced) {
        if (from >> 24 == to >> 24 && GroupOf(to) == Group::kCall) {
            old_ids[to] = from;
        }
    }
    std::set<std::string> names;
    for (const Sub& sub : subs_) {
        if (old_ids.contains(sub.id)) {
            names.insert(Fold(sub.name()));
        }
    }
    if (names.empty()) {
        return;
    }
    std::vector<const Sub*> named;
    for (const Sub& sub : subs_) {
        if (names.contains(Fold(sub.name()))) {
            named.push_back(&sub);
        }
    }
    if (named.size() <= names.size()) {
        return;  // 没有同名的
    }
    // 写入以前的先后。编号越来越大，新的总排在最后，所以按旧编号就能知道原来在哪里。
    std::vector<const Sub*> before;
    std::ranges::copy_if(named, std::back_inserter(before), [&](const Sub* sub) { return !old_ids.contains(sub->id); });
    for (const Sub* const sub : named) {
        const auto old = old_ids.find(sub->id);
        if (old != old_ids.end() && old->second) {
            before.insert(std::ranges::find_if(before, [&](const Sub* each) { return each->id > old->second; }), sub);
        }
    }
    std::vector<Callee> callees;
    for (const Sub* const sub : before) {
        callees.push_back({sub->id, Fold(sub->name()), sub, {sub->owner()}});
    }
    for (const Lost& lost : LostNames()) {
        Callee callee{lost.id, Fold(lost.name), nullptr, {}};
        for (const Sub* const sub : before) {
            if (GroupOf(lost.id) == Group::kCall && SameName(sub->name(), callee.name) && !IsBack(lost.id)) {
                callee.places.push_back(sub->owner());
            }
        }
        if (!callee.places.empty()) {
            callees.push_back(std::move(callee));
        }
    }
    const CallResolver now(std::move(named));
    const std::vector<Call> calls = CallResolver(std::move(before)).Collect(subs_, callees);
    struct Changed {
        Moved first;
        int count;
    };
    std::vector<Changed> changed;  // 每个名称一项
    for (const Call& call : calls) {
        // 这次写的代码在 SubNote 里说明。
        if (std::ranges::any_of(request_.code, [&](const NewCode& code) { return code.sub == call.from->id; })) {
            continue;
        }
        if (const std::optional<Moved> found = Compare(call, now.Reach(call, call.name))) {
            const auto same = std::ranges::find_if(changed, [&](const Changed& each) { return each.first.call->name == call.name; });
            if (same == changed.end()) {
                changed.push_back({*found, 1});
            } else {
                ++same->count;
            }
        }
    }
    for (const auto& [first, count] : changed) {
        const bool in_class = IsClass(first.before->owner());
        const std::string window = WindowCall(*first.before);
        result_.notes.push_back(
            "以前写的调用变了：" + CallText(*first.call) + "原来调用的是" + OwnerText(*first.before) + "里的，现在" +
            (first.after ? "变成调用" + OwnerText(*first.after) + "里的" : std::string("找不到了")) + "，" +
            (count > 1 ? "这样的共 " + std::to_string(count) + " 处，" : "") +
            (in_class ? "因为子类里同名的方法会代替基类的。不想这样，请换一个名称"
                      : std::string("因为") + kLookup + "，新加的和改过声明的排在最后。要调用原来的，请给其中一个改名" +
                            (window.empty() ? "" : "，或者把调用写成" + window)));
    }
}

BindResult Binder::Run() {
    MoveReferences();
    ResolveTypes();
    // 检查以后语句会变长，所以每个子程序都从后往前做，前面的位置不受影响。
    const auto check_all = [this](const Sub& sub, auto wanted) {
        std::vector<int> offsets;
        ForEachStatement(sub.code(), true, [&](int at, std::size_t) {
            if (wanted(sub.loose_at(at)) && std::ranges::find(carets_, std::pair(sub.id, at)) == carets_.end()) {
                offsets.push_back(at);
            }
        });
        std::for_each(offsets.rbegin(), offsets.rend(), [&](int at) { CheckAt(sub, at); });
    };
    std::set<std::uint32_t> tried;  // 全部语句都检查过了
    for (const NewCode& code : request_.code) {
        const auto sub = std::ranges::find(subs_, code.sub, &Sub::id);
        if (sub == subs_.end()) {
            continue;
        }
        if (code.offsets.empty()) {
            check_all(*sub, [](std::string_view text) { return !text.empty(); });
            tried.insert(sub->id);
        }
        std::for_each(code.offsets.rbegin(), code.offsets.rend(), [&](int at) { CheckAt(*sub, at); });
    }
    if (!request_.declared.empty()) {
        std::set<std::string> declared;
        for (const std::string& name : request_.declared) {
            declared.insert(Fold(name));
        }
        for (const Sub& sub : subs_) {
            bool loose = false;
            for (int i = 0; i < sub.statements() && !loose; ++i) {
                loose = !sub.loose(i).empty();
            }
            if (!loose || tried.contains(sub.id) || request_.typing == PageId{PageType::kCode, sub.owner()}) {
                continue;
            }
            check_all(sub, [&](std::string_view text) {
                return !text.empty() && std::ranges::any_of(names::Tokens(text), [&](const names::Token& token) {
                    return declared.contains(Fold(text.substr(token.begin, token.end - token.begin)));
                });
            });
        }
    }
    for (const std::uint32_t id : request_.added) {
        if (const auto sub = std::ranges::find(subs_, id, &Sub::id); sub != subs_.end()) {
            Use({Fold(sub->name()), *sub, false, true, false});
        }
    }
    NoteMoved();
    for (const Used& used : used_) {
        std::string note = used.is_constant ? ConstantNote(used) : SubNote(used);
        if (!note.empty() && result_.notes.size() < kMaxNotes) {
            result_.notes.push_back(std::move(note));
        }
    }
    return std::move(result_);
}

bool SamePages(const std::vector<RenamePage>& pages) {
    return std::ranges::all_of(pages, [](const RenamePage& page) {
        std::string text;
        return FormatPage(page.id, text) && text == page.text;
    });
}

}  // namespace

BindResult BindNames(const BindRequest& request) {
    return Binder(request).Run();
}

InheritedMethods::InheritedMethods() {
    std::vector<Sub> subs;
    const Table assemblies(Part(kAssemblies));
    for (std::uint32_t i = 0; i < assemblies.count; ++i) {
        std::uint32_t from = BaseOf(assemblies.ids[i]);
        if (!from) {
            continue;
        }
        if (subs.empty()) {
            subs = AllSubs();
        }
        auto& buffer = Field<entries::Buffer>(assemblies.object(i), 0x2C);
        const auto* const own = reinterpret_cast<const std::uint32_t*>(buffer.data);
        List list{&buffer, {own, own + buffer.length / 4}, nullptr, 0};
        std::set<std::string> names;
        for (const Sub& sub : subs) {
            if (sub.owner() == assemblies.ids[i]) {
                names.insert(Fold(sub.name()));
            }
        }
        for (int depth = 0; depth < kMaxDepth && from; ++depth, from = BaseOf(from)) {
            for (const Sub& sub : subs) {
                constexpr std::uint32_t kPublic = 8;
                if (sub.owner() == from && Field<std::uint32_t>(sub.object, 0x10) & kPublic && names.insert(Fold(sub.name())).second) {
                    list.ids.push_back(sub.id);
                }
            }
        }
        list.data = reinterpret_cast<char*>(list.ids.data());
        list.length = static_cast<std::uint32_t>(list.ids.size() * 4);
        lists_.push_back(std::move(list));  // ids 搬动以后，内容的位置不变
    }
}

void InheritedMethods::Swap() {
    for (List& list : lists_) {
        auto& buffer = *static_cast<entries::Buffer*>(list.buffer);
        std::swap(buffer.data, list.data);
        std::swap(buffer.length, list.length);
    }
}

EditState GetEditState() {
    CheckAccess();
    EditState state{};
    Protect("读取工程状态", [&] {
        const auto& log = Field<entries::Buffer>(entries::kUndo, 0x0C);
        state.position = At<int>(kUndoPosition);
        const auto end = std::min(static_cast<std::uint32_t>(std::max(state.position, 0)), log.length);
        const auto size = std::min(end, 256u);
        state.recent.assign(log.data + end - size, size);
    });
    return state;
}

RenameOutcome Rename(const RenameRequest& request) {
    if (request.dry_run) {
        CheckAccess();
    } else {
        CheckWritable();
    }
    if (GetEditState() != request.state) {
        throw Error(Reason::kChanged, "工程刚刚被改过，没有修改");
    }
    RenameOutcome outcome;
    Problem problem{Reason::kUnsupported, {}};
    bool touched = false;
    bool written = false;
    UndoPoint point;
    const ExactNames exact;
    const auto unchanged = [&] { return SamePages(request.pages); };
    const DWORD code = guard::Run([&] {
        try {
            Renamer renamer(request);
            void* const editor = request.dry_run ? nullptr : point.typing();
            constexpr std::size_t kCaretRow = 0x74;
            if (editor && renamer.Touches(RowText(editor, Field<int>(editor, kCaretRow)))) {
                throw Problem{Reason::kBusy, "用户正在编辑的这一行用到了要改的名称，没有修改。他停下 5 秒后就能改，请过几秒再试"};
            }
            renamer.Prepare();
            outcome.unclear = renamer.unclear();
            outcome.counts.resize(request.pages.size());
            for (const RenamePage& page : request.pages) {
                outcome.texts.push_back(page.text);
            }
            touched = true;
            renamer.SetNames(true);
            guard::Finally([&] { renamer.CheckTrial(outcome); }, [&] {  // 试改的名称绝不能留在工程里
                renamer.SetNames(false);
                touched = false;
            });
            renamer.JudgeCalls(outcome);
            renamer.AddNotes(outcome);
            if (request.dry_run) {
                return;
            }

            written = true;
            BeginOwnStep(nullptr);
            renamer.Write();
            if (renamer.InTree()) {
                entries::MarkTreeChanged(kHost);
            }
            entries::RefreshEditors(kHost, 0, nullptr, 0, 0);
            entries::CommitUndo(entries::kUndo, nullptr);

            const bool matched = renamer.Verify(outcome);
            if (!matched) {
                point.Return();
                const bool restored = unchanged();
                throw Problem{restored ? Reason::kUnsupported : Reason::kFailed,
                              restored ? "改名的结果和预期不同，已经恢复原状"
                                       : "改名的结果不对，而且没能恢复。请让用户检查工程，必要时用备份恢复"};
            }
        } catch (const Problem& thrown) {
            problem = thrown;
        }
    });
    if (code != 0) {
        if (written) {
            point.Crashed("改名", code, unchanged);
        }
        Fail("改名", code, touched);
    }
    if (!problem.text.empty()) {
        throw Error(problem.reason, problem.text);
    }
    return outcome;
}

void UndoRename(UndoPoint& point, const std::vector<RenamePage>& pages) {
    bool restored = false;
    Protect("撤销改名", [&] {
        point.Return();
        restored = SamePages(pages);
    }, true);
    if (!restored) {
        throw Error(Reason::kFailed, "名称改好以后，其余的内容没能写入，而且没能全部恢复。请让用户检查工程，必要时用备份恢复");
    }
}

bool JoinLastSteps() {
    constexpr std::size_t kHead = 6;  // 每条记录是 2 字节类型、4 字节长度、内容
    constexpr std::uint16_t kBegin = 1;
    constexpr std::uint16_t kEnd = 2;
    CheckAccess();
    bool joined = false;
    Protect("合并撤销步骤", [&] {
        auto& log = Field<entries::Buffer>(entries::kUndo, 0x0C);
        const auto position = static_cast<std::uint32_t>(std::max(At<int>(kUndoPosition), 0));
        struct Step {
            std::uint32_t begin_end;  // 开头那条记录的末尾
            std::uint32_t end;        // 结尾那条记录的开头
            bool own;
        };
        Step last{};
        Step previous{};
        Step step{};
        std::uint32_t at = 0;
        while (at + kHead <= position && position == log.length) {
            const auto type = Field<std::uint16_t>(log.data + at, 0);
            const auto next = at + static_cast<std::uint32_t>(kHead) + Field<std::uint32_t>(log.data + at, 2);
            if (type == kBegin) {
                step = {next, 0, false};
            } else if (type == kEnd) {
                step.end = at;
                previous = std::exchange(last, step);
            }
            step.own = step.own || type == kOwnMark;
            at = next;
        }
        if (at != position || !last.own || !previous.own) {
            return;
        }
        // 去掉前一步的结尾和后一步的开头，剩下的正好是一步。
        const std::uint32_t removed = last.begin_end - previous.end;
        std::memmove(log.data + previous.end, log.data + last.begin_end, log.length - last.begin_end);
        log.length -= removed;
        At<int>(kUndoPosition) -= static_cast<int>(removed);
        joined = true;
    }, true);
    return joined;
}

}  // namespace project
