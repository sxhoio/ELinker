#include "ide/rename.h"

#include <windows.h>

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
                                                           int what)>(0x510E10);
// 为 1 时，上面的函数会顺带把“_旧名_”开头的子程序也改名，但不改代码里的引用。用户可以在“系统配置”里改这个开关。
constexpr std::uintptr_t kRenameEventSubs = 0x675550;

constexpr std::size_t kLostNames = 0x2F4;  // 工程里的“失效编号 → 名称”对照表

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
    std::string_view loose(int index) const {
        const char* statement = data(index);
        const bool unchecked = entries::GetStatementSize(statement) > 13 && Field<std::uint16_t>(statement, 7) & 0x40;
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

bool IsClass(std::uint32_t assembly) {
    return assembly >> 28 == 4;  // 普通程序集是 0，窗口程序集是 1
}

// 各个窗口程序集里的事件子程序可以同名，例如几个窗口都有“_按钮1_被单击”。
bool AreEventTwins(std::uint32_t assembly, std::uint32_t other, std::string_view name) {
    return assembly != other && assembly >> 28 == 1 && other >> 28 == 1 && name.starts_with('_');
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

// 用户在“系统配置”里选的名称输入方式：默认按拼音或首拼匹配，同名的东西有几个时会弹框让人选。
// 设成单引号就只找写法完全相同的，由近到远：局部变量、参数、程序集变量、窗口组件、全局变量。
class ExactNames {
public:
    ExactNames() : saved_(std::exchange(At<char>(kInputMode), '\'')) {}
    ~ExactNames() { At<char>(kInputMode) = saved_; }
    ExactNames(const ExactNames&) = delete;
    ExactNames& operator=(const ExactNames&) = delete;

private:
    static constexpr std::uintptr_t kInputMode = 0x67555C;
    const char saved_;
};

// 让 IDE 检查写在 sub 里的一段代码，但不写入工程，也不提示错误。
Parsed Check(const Sub& sub, const std::string& text) {
    const ExactNames exact;
    entries::Buffer buffer;
    entries::InitBuffer(&buffer);
    const bool ok = entries::CheckText(sub.id, sub.object, 0, text.c_str(), 1, &buffer, nullptr, nullptr, 0, 0, 0, 0, 0) != 0;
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
    void CheckDuplicate(const Target& target) const;
    void CheckMeaning(const Target& target, bool renamed) const;
    std::vector<Sub> Samples(const Target& target) const;
    bool Uses(const Sub& sub, const Target& target) const;
    bool Affected(PageId page) const;
    bool Unique(const Target& target) const;
    std::string Place(const Sub& sub) const;

    const RenameRequest& request_;
    std::vector<Target> targets_;
    std::vector<Sub> subs_;
    names::Pairs pairs_;
    std::vector<Loose> loose_;
    std::vector<Lost> lost_;             // 名称要跟着改的失效编号
    std::vector<std::string> unclear_;
    bool fills_entry_ = false;  // 要给 DLL 命令补上“库中对应命令名”
};

std::string Renamer::Place(const Sub& sub) const {
    const void* assembly = Table(Part(kAssemblies)).find(sub.owner());
    return "“" + (assembly ? GbkToUtf8(Text(assembly, 0)) + "”的“" : std::string()) + GbkToUtf8(sub.name()) + "”";
}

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
                unclear_.push_back(Place(sub) + "：" + GbkToUtf8(text));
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
        if (lost.id != target.id && GroupOf(lost.id) == GroupOf(target.id) && Fold(lost.name) == name) {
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
                        other = Place(sub);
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
    // 别的窗口也有同名的事件子程序时，检查过的语句按编号引用，不受影响；还是原文的语句编译时 IDE 会弹框问是哪一个。
    if (target.kind() == NameKind::kSub && std::ranges::any_of(subs_, [&](const Sub& sub) {
            return AreEventTwins(sub.owner(), target.owner, target.change->new_name) && SameName(sub.name(), name);
        })) {
        const auto called = std::ranges::find_if(loose_, [](const Loose& loose) { return loose.count > 0; });
        if (called == loose_.end()) {
            return;
        }
        throw Problem{Reason::kUnsupported, Place(called->sub) + "里直接调用了" + target.shown_old() + "，而别的窗口也有" + target.shown_new() +
                                                "，编译时分不清是哪一个，没有修改。请先编译一次再改，或者换一个名称"};
    }
    const auto fail = [&](const Sub& sub, const std::string& what) {
        throw Problem{Reason::kUnsupported, "在" + Place(sub) + "里，" + target.shown_new() + what + "，没有修改。请换一个名称"};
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
    for (const Loose& loose : loose_) {
        if (loose.parsed.ok && Check(loose.sub, loose.after).data != loose.parsed.data) {
            throw Problem{Reason::kUnsupported, Place(loose.sub) + "里的“" + GbkToUtf8(loose.text) +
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
    const void* const place[] = {nullptr, nullptr, nullptr, kProject};  // 只用到最后一项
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
        entries::Buffer buffer;
        entries::InitBuffer(&buffer);
        if (entries::AppendBuffer(&buffer, data.data(), static_cast<int>(data.size()))) {
            entries::ReplaceStatement(loose.sub.id, loose.sub.object, loose.sub.offset(loose.index), &buffer);
        }
        entries::FreeBuffer(&buffer);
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
            if (sub.id != target.id && IsClass(sub.owner()) && Fold(sub.name()) == Fold(old_name) &&
                sub.owner() != target.owner && (derives(sub.owner(), target.owner) || derives(target.owner, sub.owner()))) {
                outcome.notes.push_back(Place(sub) + "是基类或子类里的同名方法，靠名称互相代替，改名后不再是同一个");
            }
        }
    }
}

bool SamePages(const std::vector<RenamePage>& pages) {
    return std::ranges::all_of(pages, [](const RenamePage& page) {
        std::string text;
        return FormatPage(page.id, text) && text == page.text;
    });
}

}  // namespace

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
            try {
                renamer.CheckTrial(outcome);
                renamer.SetNames(false);
            } catch (...) {  // 包括内存不足。试改的名称绝不能留在工程里
                renamer.SetNames(false);
                throw;
            }
            touched = false;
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
