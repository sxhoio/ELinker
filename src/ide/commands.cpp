#include "ide/commands.h"

#include <epl_sdk.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <optional>
#include <string_view>
#include <tuple>
#include <utility>

#include "ide/access.h"
#include "ide/gbk.h"
#include "ide/guard.h"
#include "ide/project.h"
#include "ide/workspace.h"

namespace commands {
namespace {

using namespace project::access;

constexpr std::uintptr_t kLoadedLibraries = 0x675B68;       // LIB_INFO* 数组，第一个是系统核心支持库
constexpr std::uintptr_t kLoadedLibrariesBytes = 0x675B88;
constexpr std::uintptr_t kLoadedLibraryFiles = 0x675B54;    // CString 数组，例如 krnln，顺序相同
constexpr std::size_t kProjectLibraries = 0xAC;             // 工程按自己的编号排的 LIB_INFO*
constexpr std::size_t kProjectLibraryCount = 0xB0;
constexpr std::string_view kPlainSubsHolder = "__HIDDEN_TEMP_MOD__";  // 装着一个模块的普通子程序的隐藏程序集
constexpr char kModule[] = "模块";

// 个数超过这些说明支持库的信息不可信。
constexpr int kMaxItems = 20000;
constexpr int kMaxArguments = 200;
constexpr int kMaxMembers = 500;

// ---------------------------------------------------------------- 读字符串

// 支持库里的字符串。空指针当作空串，太长的截断，防止没有结尾的字符串一直读下去。
std::string_view Str(const char* text, std::size_t limit = 200) {
    return reinterpret_cast<std::uintptr_t>(text) < 0x10000 ? std::string_view() : std::string_view(text, strnlen(text, limit));
}

std::string Utf8(std::string_view gbk) {
    return GbkToUtf8(gbk);
}

std::string Explain(const char* text) {
    return Utf8(Str(text, 2000));
}

bool Sane(int count, int limit) {
    return count > 0 && count <= limit;
}

// ---------------------------------------------------------------- 匹配

bool IsLead(char c) {
    return static_cast<unsigned char>(c) >= 0x81;
}

char Lower(char c) {
    return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 'a' - 'A') : c;
}

// 从 i 开始的字符占几个字节。
std::size_t Width(std::string_view text, std::size_t i) {
    return IsLead(text[i]) && i + 1 < text.size() ? 2 : 1;
}

bool StartsWith(std::string_view text, std::string_view word) {
    if (text.size() < word.size()) {
        return false;
    }
    for (std::size_t i = 0; i < word.size(); i += Width(word, i)) {
        // 汉字的第二个字节可能和字母相同，不能转小写。
        const bool same = Width(word, i) == 2 ? text[i] == word[i] && text[i + 1] == word[i + 1] : Lower(text[i]) == word[i];
        if (!same) {
            return false;
        }
    }
    return true;
}

bool Contains(std::string_view text, std::string_view word) {
    for (std::size_t i = 0; i + word.size() <= text.size(); i += Width(text, i)) {
        if (StartsWith(text.substr(i), word)) {
            return true;
        }
    }
    return false;
}

// word 的各个字是不是依次出现在 text 里，例如“取长度”和“取文本长度”。
bool ContainsScattered(std::string_view text, std::string_view word) {
    std::size_t next = 0;
    for (std::size_t i = 0; i < text.size() && next < word.size(); i += Width(text, i)) {
        const std::size_t width = Width(word, next);
        if (StartsWith(text.substr(i), word.substr(next, width))) {
            next += width;
        }
    }
    return next >= word.size();
}

enum Rank { kExact, kPrefix, kInName, kInEnglishName, kScattered, kInExplain, kNoMatch };

// 要找的文本，GBK，英文字母是小写。
struct Needle {
    std::vector<std::string> words;
    std::string joined;  // 各个词连在一起
    bool dotted;         // 写成了“类型.方法”
};

Rank Match(const Needle& needle, std::string_view name, std::string_view english, std::string_view explain) {
    if (name.empty()) {
        return kNoMatch;
    }
    if (StartsWith(name, needle.joined)) {
        return name.size() == needle.joined.size() ? kExact : kPrefix;
    }
    const auto all_in = [&](std::string_view text) {
        return std::ranges::all_of(needle.words, [&](const std::string& word) { return Contains(text, word); });
    };
    if (all_in(name)) {
        return kInName;
    }
    if (!english.empty() && all_in(english)) {
        return english.size() == needle.joined.size() ? kPrefix : kInEnglishName;
    }
    if (needle.joined.size() > 2 && ContainsScattered(name, needle.joined)) {
        return kScattered;
    }
    const bool found = std::ranges::all_of(
        needle.words, [&](const std::string& word) { return Contains(name, word) || Contains(explain, word); });
    return found ? kInExplain : kNoMatch;
}

// 对象方法：平时只看方法名，写了点号才连类型名一起看。
Rank MatchMethod(const Needle& needle, std::string_view type, std::string_view name, std::string_view english,
                 std::string_view explain) {
    if (!needle.dotted) {
        return Match(needle, name, english, explain);
    }
    return Match(needle, std::string(type) + "." + std::string(name), {}, {});
}

// 排序依据：匹配程度，名称长短，原来的先后。
using Order = std::tuple<int, std::size_t, int>;

// ---------------------------------------------------------------- 类型名称

const char* SystemTypeName(DATA_TYPE type) {
    switch (type) {
        case _SDT_ALL: return "通用型";
        case SDT_BYTE: return "字节型";
        case SDT_SHORT: return "短整数型";
        case SDT_INT: return "整数型";
        case SDT_INT64: return "长整数型";
        case SDT_FLOAT: return "小数型";
        case SDT_DOUBLE: return "双精度小数型";
        case SDT_BOOL: return "逻辑型";
        case SDT_DATE_TIME: return "日期时间型";
        case SDT_TEXT: return "文本型";
        case SDT_BIN: return "字节集";
        case SDT_SUB_PTR: return "子程序指针";
        case SDT_STATMENT: return "条件语句型";
        default: return nullptr;
    }
}

std::string LibraryTypeName(const LIB_INFO* library, int index) {
    if (!library || index < 1 || index > library->m_nDataTypeCount || !Sane(library->m_nDataTypeCount, kMaxItems)) {
        return "（未知类型）";
    }
    return Utf8(Str(library->m_pDataType[index - 1].m_szName));
}

// 支持库信息里的类型：高 16 位是 0 指本库，1 指系统核心支持库。
std::string TypeName(DATA_TYPE type, const LIB_INFO* library, const LIB_INFO* core) {
    if (type == _SDT_NULL) {
        return {};
    }
    if (const char* name = SystemTypeName(type)) {
        return name;
    }
    return LibraryTypeName(HIWORD(type) == 0 ? library : HIWORD(type) == 1 ? core : nullptr, LOWORD(type));
}

// 工程里的类型：用户和模块的类型按编号查表，支持库按工程自己的编号。
std::string ProjectTypeName(DATA_TYPE type) {
    if (type == _SDT_NULL) {
        return {};
    }
    if (const char* name = SystemTypeName(type)) {
        return name;
    }
    const DWORD kind = type >> 24;
    if (kind == 0x41 || kind == 0x49) {  // 自定义数据类型、类
        const void* object = Table(Part(kind == 0x41 ? kDataTypes : kAssemblies)).find(type);
        return object ? Utf8(Text(object, 0)) : "（未知类型）";
    }
    const int library = HIWORD(type);
    return LibraryTypeName(library >= 1 && library <= Field<int>(kProject, kProjectLibraryCount)
                               ? Field<const LIB_INFO* const*>(kProject, kProjectLibraries)[library - 1]
                               : nullptr,
                           LOWORD(type));
}

// ---------------------------------------------------------------- 支持库

struct Library {
    const LIB_INFO* info;
    std::string file;
    HMODULE module;  // 增加过引用计数，防止查找期间被卸载。信息是 IDE 现生成的就没有模块，为空
};

struct Hit {
    Order order;
    Command::Kind kind;
    const Library* library;
    const void* item;                 // CMD_INFO、LIB_DATA_TYPE_INFO 或 LIB_CONST_INFO
    const LIB_DATA_TYPE_INFO* owner;  // 方法所属的类型
};

constexpr WORD kHiddenCommand = CT_IS_HIDED | CT_IS_ERROR;
constexpr DWORD kHiddenType = LDT_IS_HIDED | LDT_IS_ERROR;

void FindInLibrary(const Library& library, const Needle& needle, std::vector<Hit>& hits) {
    const LIB_INFO& info = *library.info;
    if (info.m_dwState & LBS_NO_EDIT_INFO) {
        return;
    }
    const auto add = [&](Rank rank, std::string_view name, Command::Kind kind, const void* item,
                         const LIB_DATA_TYPE_INFO* owner = nullptr) {
        if (rank != kNoMatch) {
            hits.push_back({{rank, name.size(), static_cast<int>(hits.size())}, kind, &library, item, owner});
        }
    };
    const int command_count = Sane(info.m_nCmdCount, kMaxItems) && info.m_pBeginCmdInfo ? info.m_nCmdCount : 0;
    for (int i = 0; i < command_count; ++i) {
        const CMD_INFO& command = info.m_pBeginCmdInfo[i];
        if (command.m_shtCategory != -1 && !(command.m_wState & kHiddenCommand)) {
            const auto name = Str(command.m_szName);
            add(Match(needle, name, Str(command.m_szEgName), Str(command.m_szExplain, 2000)), name,
                Command::Kind::kCommand, &command);
        }
    }
    for (int i = 0; Sane(info.m_nDataTypeCount, kMaxItems) && info.m_pDataType && i < info.m_nDataTypeCount; ++i) {
        const LIB_DATA_TYPE_INFO& type = info.m_pDataType[i];
        if (type.m_dwState & kHiddenType) {
            continue;
        }
        const auto type_name = Str(type.m_szName);
        add(Match(needle, type_name, Str(type.m_szEgName), Str(type.m_szExplain, 2000)), type_name,
            Command::Kind::kDataType, &type);
        for (int k = 0; Sane(type.m_nCmdCount, kMaxItems) && type.m_pnCmdsIndex && k < type.m_nCmdCount; ++k) {
            const int index = type.m_pnCmdsIndex[k];
            if (index < 0 || index >= command_count || info.m_pBeginCmdInfo[index].m_wState & kHiddenCommand) {
                continue;
            }
            const CMD_INFO& command = info.m_pBeginCmdInfo[index];
            const auto name = Str(command.m_szName);
            add(MatchMethod(needle, type_name, name, Str(command.m_szEgName), Str(command.m_szExplain, 2000)), name,
                Command::Kind::kMethod, &command, &type);
        }
    }
    for (int i = 0; Sane(info.m_nLibConstCount, kMaxItems) && info.m_pLibConst && i < info.m_nLibConstCount; ++i) {
        const LIB_CONST_INFO& constant = info.m_pLibConst[i];
        const auto name = Str(constant.m_szName);
        add(Match(needle, name, Str(constant.m_szEgName), Str(constant.m_szExplain, 2000)), name,
            Command::Kind::kConstant, &constant);
    }
}

// 换行、制表符这类看不见的字符写出名字，例如“（回车）（换行）”。
std::string Quoted(const char* text) {
    std::string shown = "“";
    for (const char c : Utf8(Str(text, 500))) {
        const auto code = static_cast<unsigned char>(c);
        if (code >= 0x20 && code != 0x7F) {
            shown += c;
        } else if (c == '\r') {
            shown += "（回车）";
        } else if (c == '\n') {
            shown += "（换行）";
        } else if (c == '\t') {
            shown += "（制表符）";
        } else {
            shown += "（字符 " + std::to_string(code) + "）";
        }
    }
    return shown + "”";
}

std::string DefaultValue(const ARG_INFO& argument) {
    if (!(argument.m_dwState & AS_HAS_DEFAULT_VALUE)) {
        return {};
    }
    switch (argument.m_dtType) {
        case SDT_BOOL: return argument.m_nDefault ? "真" : "假";
        case SDT_TEXT: return Quoted(reinterpret_cast<const char*>(argument.m_nDefault));
        default: return std::to_string(argument.m_nDefault);
    }
}

void Describe(const CMD_INFO& info, const LIB_INFO* library, const LIB_INFO* core, Command& command) {
    command.name += Utf8(Str(info.m_szName));
    command.explain = Explain(info.m_szExplain);
    command.repeat_last = info.m_wState & CT_ALLOW_APPEND_NEW_ARG;
    command.return_type = TypeName(info.m_dtRetValType, library, core);
    if (!command.return_type.empty() && info.m_wState & CT_RETRUN_ARY_TYPE_DATA) {
        command.return_type += "[]";
    }
    for (int i = 0; Sane(info.m_nArgCount, kMaxArguments) && info.m_pBeginArgInfo && i < info.m_nArgCount; ++i) {
        const ARG_INFO& argument = info.m_pBeginArgInfo[i];
        const DWORD state = argument.m_dwState;
        command.arguments.push_back(
            {Utf8(Str(argument.m_szName)), TypeName(argument.m_dtType, library, core), Explain(argument.m_szExplain),
             DefaultValue(argument), (state & (AS_HAS_DEFAULT_VALUE | AS_DEFAULT_VALUE_IS_EMPTY)) != 0,
             (state & (AS_RECEIVE_VAR | AS_RECEIVE_VAR_ARRAY | AS_RECEIVE_VAR_OR_ARRAY)) != 0,
             (state & (AS_RECEIVE_VAR_ARRAY | AS_RECEIVE_ARRAY_DATA)) != 0});
    }
}

void Describe(const LIB_DATA_TYPE_INFO& info, const LIB_INFO* library, const LIB_INFO* core, Command& command) {
    command.name = Utf8(Str(info.m_szName));
    command.explain = Explain(info.m_szExplain);
    const bool is_enum = info.m_dwState & LDT_ENUM;
    const bool is_unit = info.m_dwState & LDT_WIN_UNIT;
    if (!is_unit || is_enum) {
        for (int i = 0; Sane(info.m_nElementCount, kMaxMembers) && info.m_pElementBegin && i < info.m_nElementCount; ++i) {
            const LIB_DATA_TYPE_ELEMENT& element = info.m_pElementBegin[i];
            if (!(element.m_dwState & LES_HIDED) && !Str(element.m_szName).empty()) {
                command.members.push_back({Utf8(Str(element.m_szName)), is_enum ? std::to_string(element.m_nDefault)
                                                                              : TypeName(element.m_dtType, library, core)});
            }
        }
    }
    if (is_unit && !is_enum) {
        for (int i = 0; Sane(info.m_nPropertyCount, kMaxMembers) && info.m_pPropertyBegin && i < info.m_nPropertyCount; ++i) {
            if (!(info.m_pPropertyBegin[i].m_wState & UW_IS_HIDED)) {
                command.properties.push_back(Utf8(Str(info.m_pPropertyBegin[i].m_szName)));
            }
        }
        command.events = EventNames(info.m_pEventBegin, info.m_nEventCount);
    }
    for (int i = 0; Sane(info.m_nCmdCount, kMaxMembers) && info.m_pnCmdsIndex && i < info.m_nCmdCount; ++i) {
        const int index = info.m_pnCmdsIndex[i];
        if (index >= 0 && index < library->m_nCmdCount && !(library->m_pBeginCmdInfo[index].m_wState & kHiddenCommand)) {
            command.methods.push_back(Utf8(Str(library->m_pBeginCmdInfo[index].m_szName)));
        }
    }
}

void Describe(const LIB_CONST_INFO& info, Command& command) {
    command.name = "#" + Utf8(Str(info.m_szName));
    command.explain = Explain(info.m_szExplain);
    char number[40];
    switch (info.m_shtType) {
        case CT_NUM:
            std::snprintf(number, sizeof(number), "%.15g", info.m_dbValue);
            command.value = number;
            break;
        case CT_BOOL: command.value = info.m_dbValue != 0 ? "真" : "假"; break;
        case CT_TEXT: command.value = Quoted(info.m_szText); break;
        default: break;
    }
}

Command Describe(const Hit& hit, const LIB_INFO* core) {
    Command command;
    command.kind = hit.kind;
    const LIB_INFO* library = hit.library->info;
    command.library = Utf8(Str(library->m_szName));
    switch (hit.kind) {
        case Command::Kind::kMethod:
            command.name = Utf8(Str(hit.owner->m_szName)) + ".";
            [[fallthrough]];
        case Command::Kind::kCommand: Describe(*static_cast<const CMD_INFO*>(hit.item), library, core, command); break;
        case Command::Kind::kDataType:
            Describe(*static_cast<const LIB_DATA_TYPE_INFO*>(hit.item), library, core, command);
            break;
        default: Describe(*static_cast<const LIB_CONST_INFO*>(hit.item), command); break;
    }
    return command;
}

// ---------------------------------------------------------------- 主线程部分

struct ModuleHit {
    Order order;
    const void* sub;
    const void* owner;  // 所属的类，普通子程序为空
};

struct FromMain {
    std::vector<Library> libraries;
    std::vector<std::pair<Order, Command>> modules;
    int module_total = 0;
};

// 取支持库列表，并防止它们在查找期间被用户卸载。
void PinLibraries(std::vector<Library>& libraries) {
    const std::uint32_t count = std::min<std::uint32_t>(At<std::uint32_t>(kLoadedLibrariesBytes) / 4, 1000);
    const LIB_INFO* const* infos = count ? At<const LIB_INFO* const*>(kLoadedLibraries) : nullptr;
    for (std::uint32_t i = 0; i < count; ++i) {
        Library library{infos[i], Utf8(Text(At<const void*>(kLoadedLibraryFiles), i * 4)), nullptr};
        // OCX 包装成的库（例如 Windows 媒体播放器）整个在堆上，取不到模块，照样要查。万一查找中途被卸载，
        // 下面读它时有异常保护。
        GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<const char*>(library.info->m_pfnNotify),
                           &library.module);
        libraries.push_back(std::move(library));
    }
}

// 模块的子程序都带隐藏标志。用户自己的子程序不在这里找，用 search_code。
void FindInModules(const Needle& needle, int limit, FromMain& result) {
    constexpr std::uint32_t kHidden = 0x80;
    const Table assemblies(Part(kAssemblies));
    const Table subs(Part(kSubs));
    // 同一个程序集的子程序基本是连着的，记住上一个就不用每次都查表。
    std::uint32_t owner_id = 0;
    const void* last_owner = nullptr;
    const auto owner_of = [&](const void* sub) {
        if (const auto id = Field<std::uint32_t>(sub, 0x0C); id != owner_id) {
            owner_id = id;
            last_owner = assemblies.find(id);
        }
        return last_owner;
    };
    std::vector<ModuleHit> hits;
    for (std::uint32_t i = 0; i < subs.count; ++i) {
        const void* sub = subs.object(i);
        if (!(Field<std::uint32_t>(sub, 0x10) & kHidden)) {
            continue;
        }
        const std::string_view name = Text(sub, 0);
        if (name.starts_with('_')) {
            continue;  // 类的 _初始化 和 _销毁 不能调用
        }
        const void* owner = needle.dotted ? owner_of(sub) : nullptr;
        const Rank rank = needle.dotted ? MatchMethod(needle, owner ? Text(owner, 0) : std::string_view(), name, {}, {})
                                        : Match(needle, name, {}, Text(sub, 0x08));
        if (rank != kNoMatch) {
            hits.push_back({{rank, name.size(), static_cast<int>(i)}, sub, owner_of(sub)});
        }
    }
    result.module_total = static_cast<int>(hits.size());
    std::ranges::sort(hits, {}, &ModuleHit::order);
    hits.resize(std::min(hits.size(), static_cast<std::size_t>(limit)));

    for (const ModuleHit& hit : hits) {
        Command command;
        command.library = kModule;
        const std::string_view owner = hit.owner ? Text(hit.owner, 0) : std::string_view();
        const bool plain = owner.empty() || owner == kPlainSubsHolder;
        command.kind = plain ? Command::Kind::kModuleSub : Command::Kind::kModuleMethod;
        command.name = (plain ? std::string() : Utf8(owner) + ".") + Utf8(Text(hit.sub, 0));
        command.explain = Utf8(Text(hit.sub, 0x08));
        command.return_type = ProjectTypeName(Field<DATA_TYPE>(hit.sub, 0x14));
        const void* records = &Field<std::byte>(hit.sub, 0x38);
        const int count = RecordCount(records);
        const auto* data = count ? Field<const std::uint32_t*>(records, 0x10) : nullptr;
        for (int i = 0; i < std::min(count, kMaxArguments); ++i) {
            // 一条记录：类型 4 字节，标志 2 字节，数组维数 1 字节和各维大小，名称，备注。
            const auto* record = reinterpret_cast<const char*>(data + 2 * count) + data[count + i] + 4;
            const auto flags = Field<std::uint16_t>(record, 4);
            const char* name = record + 7 + 4 * static_cast<unsigned char>(record[6]);
            const std::string_view name_text = Str(name);
            command.arguments.push_back({Utf8(name_text), ProjectTypeName(Field<DATA_TYPE>(record, 0)),
                                         Explain(name + name_text.size() + 1), {}, (flags & 4) != 0, (flags & 2) != 0,
                                         (flags & 8) != 0});
        }
        result.modules.emplace_back(hit.order, std::move(command));
    }
}

// ---------------------------------------------------------------- 查询

Needle Prepare(const std::string& text) {
    Needle needle{};
    if (text.find('#') != std::string::npos && text.find_first_not_of("# \t") == std::string::npos) {
        throw Workspace::Problem("只给“#”查不了。常量要连名称里的词一起查，例如“#换行”");
    }
    std::string bad;
    const std::optional<std::string> gbk = Utf8ToGbk(text, bad);
    if (!gbk) {
        throw Workspace::Problem("查询里的“" + bad + "”不在 GBK 字符集里，不会出现在任何命令中");
    }
    std::string word;
    const auto finish = [&] {
        if (!word.empty()) {
            needle.joined += word;
            needle.words.push_back(std::exchange(word, {}));
        }
    };
    for (std::size_t i = 0; i < gbk->size(); i += Width(*gbk, i)) {
        const std::string_view c = std::string_view(*gbk).substr(i, Width(*gbk, i));
        if (c == " " || c == "\t" || c == "\xA1\xA1") {
            finish();
        } else if (c != "#") {  // 常量的井号
            word += c.size() == 1 ? std::string(1, Lower(c[0])) : std::string(c);
        }
    }
    finish();
    // 结果里数据类型写成“数据类型 名称”，照着查也要能查到。
    if (needle.words.size() > 1 && needle.words.front() == Utf8ToGbk("数据类型", bad)) {
        needle.joined.erase(0, needle.words.front().size());
        needle.words.erase(needle.words.begin());
    }
    if (needle.words.empty() || text.size() > 300) {
        throw Workspace::Problem("query 不能为空，也不能超过 300 个字节");
    }
    needle.dotted = needle.joined.find('.') != std::string::npos;
    return needle;
}

// 支持库名称和文件名去掉空格，和同样去掉空格的 library 参数比较。
std::string Squash(std::string_view text) {
    std::string squashed;
    for (std::size_t i = 0; i < text.size(); i += Width(text, i)) {
        const std::string_view c = text.substr(i, Width(text, i));
        if (c != " " && c != "\t" && c != "\xA1\xA1" && c != "#") {
            squashed += c;
        }
    }
    return squashed;
}

}  // namespace

std::vector<std::string> EventNames(const void* events, int count) {
    std::vector<std::string> names;
    const char* next = static_cast<const char*>(events);
    for (int i = 0; next && Sane(count, kMaxMembers) && i < count; ++i) {
        // 两种结构开头的名称、说明和状态位置相同。
        const EVENT_INFO& event = *reinterpret_cast<const EVENT_INFO*>(next);
        if (!(event.m_dwState & EV_IS_HIDED)) {
            names.push_back(Utf8(Str(event.m_szName)));
        }
        next += event.m_dwState & static_cast<DWORD>(EV_IS_VER2) ? sizeof(EVENT_INFO2) : sizeof(EVENT_INFO);
    }
    return names;
}

Result Search(MainThread& main_thread, const Query& query) {
    const Needle needle = Prepare(query.text);
    const Needle filter = query.library.empty() ? Needle{} : Prepare(query.library);
    const int limit = std::clamp(query.limit, 1, 100);
    const auto wanted = [&](std::string_view name) {
        return filter.words.empty() || Contains(Squash(name), filter.joined);
    };
    std::string unused;
    const bool with_modules = wanted(*Utf8ToGbk(kModule, unused));

    FromMain main = main_thread.Call([&] {
        FromMain result;
        bool has_project = true;
        try {
            CheckAccess();
        } catch (const project::Error& error) {
            if (error.reason != project::Error::Reason::kNoProject) {
                throw;
            }
            has_project = false;
        }
        Protect("查找命令", [&] {
            if (has_project && with_modules) {
                FindInModules(needle, limit, result);
            }
            PinLibraries(result.libraries);
        });
        return result;
    });

    Result result;
    result.total = main.module_total;
    std::vector<Hit> hits;
    const LIB_INFO* core = main.libraries.empty() ? nullptr : main.libraries.front().info;
    for (const Library& library : main.libraries) {
        // 每个支持库单独保护：信息里有坏指针时只放弃这一个。
        const DWORD code = guard::Run([&] {
            if (wanted(Str(library.info->m_szName)) || wanted(*Utf8ToGbk(library.file, unused))) {
                FindInLibrary(library, needle, hits);
            }
        });
        if (code != 0) {
            result.unreadable.push_back(library.file);
        }
    }
    result.total += static_cast<int>(hits.size());

    const std::size_t kept = std::min(hits.size(), static_cast<std::size_t>(limit));
    // 序号只在一个支持库内部有意义，跨库时靠先后稳定排序。
    std::ranges::stable_sort(hits, [](const Hit& a, const Hit& b) {
        return std::pair(std::get<0>(a.order), std::get<1>(a.order)) < std::pair(std::get<0>(b.order), std::get<1>(b.order));
    });
    std::vector<std::pair<Order, Command>> all = std::move(main.modules);
    for (std::size_t i = 0; i < kept; ++i) {
        Command command;
        if (guard::Run([&] { command = Describe(hits[i], core); }) == 0) {
            all.emplace_back(hits[i].order, std::move(command));
        } else if (!std::ranges::count(result.unreadable, hits[i].library->file)) {
            result.unreadable.push_back(hits[i].library->file);
        }
    }
    std::ranges::stable_sort(all, [](const auto& a, const auto& b) {
        return std::pair(std::get<0>(a.first), std::get<1>(a.first)) < std::pair(std::get<0>(b.first), std::get<1>(b.first));
    });
    for (std::size_t i = 0; i < std::min(all.size(), static_cast<std::size_t>(limit)); ++i) {
        result.found.push_back(std::move(all[i].second));
    }
    for (const Library& library : main.libraries) {
        if (library.module) {
            FreeLibrary(library.module);
        }
    }
    return result;
}

}  // namespace commands
