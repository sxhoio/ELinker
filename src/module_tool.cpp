#include "module_tool.h"

#include <algorithm>
#include <filesystem>

#include "app_data.h"
#include "ide.h"
#include "ide/gbk.h"
#include "ide/modules.h"
#include "ide/project.h"
#include "ide_info.h"
#include "text.h"
#include "tool_support.h"

using nlohmann::json;
namespace fs = std::filesystem;

namespace {

constexpr std::size_t kMaxUses = 50;     // 结果里最多列几处引用
constexpr std::size_t kMaxPath = 255;    // IDE 取模块路径的缓冲区是 256 字节
constexpr int kWholePage = 1'000'000;

// ---------------------------------------------------------------- 找引用

// 取一个 UTF-8 字符，返回它占几个字节。
std::size_t Decode(std::string_view text, std::size_t i, char32_t& code) {
    const auto lead = static_cast<unsigned char>(text[i]);
    const std::size_t width = lead < 0x80 ? 1 : lead < 0xE0 ? 2 : lead < 0xF0 ? 3 : 4;
    code = width == 1 ? lead : lead & (0x3F >> (width - 1));
    for (std::size_t k = 1; k < width && i + k < text.size(); ++k) {
        code = (code << 6) | (static_cast<unsigned char>(text[i + k]) & 0x3F);
    }
    return std::min(width, text.size() - i);
}

// 能出现在名称里的字符。中文和全角标点、运算符不算。
bool IsNameChar(char32_t c) {
    if (c < 0x80) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
    }
    return !(c == 0xD7 || c == 0xF7 || (c >= 0x2000 && c <= 0x206F) || (c >= 0x2190 && c <= 0x22FF) ||
             (c >= 0x3000 && c <= 0x303F) || (c >= 0xFF00 && c <= 0xFF0F) || (c >= 0xFF1A && c <= 0xFF20) ||
             (c >= 0xFF3B && c <= 0xFF3E) || c == 0xFF40 || (c >= 0xFF5B && c <= 0xFF65));
}

// 声明行的关键字。这些行里除了类型以外都是新起的名字和备注。
bool IsDeclaration(std::string_view word) {
    static constexpr std::string_view kWords[] = {"版本",     "支持库", "程序集",   "程序集变量", "子程序",  "参数",
                                                  "局部变量", "全局变量", "数据类型", "成员",       "DLL命令"};
    return std::ranges::find(kWords, word) != std::end(kWords);
}

// 声明行里第二项（类型）的内容。
std::string_view TypeField(std::string_view rest) {
    const std::size_t comma = rest.find(',');
    if (comma == std::string_view::npos) {
        return {};
    }
    rest.remove_prefix(comma + 1);
    return rest.substr(0, rest.find(','));
}

// code 是一行里要检查的部分。
void ScanCode(std::string_view code, const std::unordered_set<std::string>& names, std::vector<std::string>& found) {
    bool quoted = false;
    char32_t before = 0;  // 名称前面紧挨着的字符
    for (std::size_t i = 0; i < code.size();) {
        char32_t c;
        const std::size_t width = Decode(code, i, c);
        if (quoted) {
            quoted = c != 0x201D && c != '"';
        } else if (c == 0x201C || c == '"') {
            quoted = true;
        } else if (c == '\'') {
            return;  // 后面是备注
        } else if (IsNameChar(c)) {
            std::size_t end = i + width;
            while (end < code.size()) {
                char32_t next;
                const std::size_t size = Decode(code, end, next);
                if (!IsNameChar(next)) {
                    break;
                }
                end += size;
            }
            if (before != '.') {
                std::string name = (before == '#' ? "#" : "") + std::string(code.substr(i, end - i));
                if (names.contains(name) && !std::ranges::count(found, name)) {
                    found.push_back(std::move(name));
                }
            }
            before = 0;
            i = end;
            continue;
        }
        before = c;
        i += width;
    }
}

// ---------------------------------------------------------------- 模块

struct Listed {
    std::vector<modules::Module> modules;
    std::vector<modules::LibraryRef> libraries;
};

bool SamePath(const std::wstring& a, const std::wstring& b) {
    return CompareStringOrdinal(a.c_str(), -1, b.c_str(), -1, TRUE) == CSTR_EQUAL;
}

std::wstring Wide(const std::string& gbk) {
    return FromUtf8(GbkToUtf8(gbk));
}

json Prompts(const std::vector<std::string>& prompts) {
    json list = json::array();
    for (const std::string& prompt : prompts) {
        list.push_back(GbkToUtf8(prompt));
    }
    return list;
}

std::string PromptText(const std::vector<std::string>& prompts) {
    std::string text;
    for (const std::string& prompt : prompts) {
        text += "【" + GbkToUtf8(prompt) + "】";
    }
    return text.empty() ? text : "IDE 弹出过这些提示（已自动回答）：" + text + "。";
}

std::vector<modules::Module> Modules(MainThread& main_thread) {
    return main_thread.Call(modules::ListModules);
}

json ListModules(MainThread& main_thread) {
    const Listed listed = main_thread.Call([] {
        return Listed{modules::ListModules(), modules::ProjectLibraries()};
    });
    json modules = json::array();
    for (const modules::Module& module : listed.modules) {
        std::error_code ignored;
        modules.push_back({{"name", GbkToUtf8(module.name)},
                           {"path", GbkToUtf8(module.path)},
                           {"exists", fs::is_regular_file(Wide(module.path), ignored)}});
    }
    json libraries = json::array();
    for (const modules::LibraryRef& library : listed.libraries) {
        libraries.push_back(
            {{"file", GbkToUtf8(library.file)}, {"name", GbkToUtf8(library.name)}, {"loaded", library.loaded}});
    }
    return {{"modules", std::move(modules)}, {"libraries", std::move(libraries)}};
}

// 核对要导入的文件，返回给 IDE 用的 GBK 路径。
std::string ModuleFile(const fs::path& path) {
    if (!path.is_absolute()) {
        throw ToolError("file_path 要写完整路径，例如 D:\\模块\\精易模块.ec。没有导入");
    }
    std::error_code ignored;
    if (!fs::is_regular_file(path, ignored)) {
        throw ToolError("没有这个文件：" + ToUtf8(path.wstring()) + "。没有导入");
    }
    if (_wcsicmp(path.extension().c_str(), L".ec") != 0) {
        throw ToolError("易模块文件的扩展名是 .ec。没有导入");
    }
    if (const std::string problem = CheckModuleHeader(ReadFileBytes(path.wstring(), 8)); !problem.empty()) {
        throw ToolError(problem + "。没有导入");
    }
    std::string bad;
    const std::optional<std::string> gbk = Utf8ToGbk(ToUtf8(path.wstring()), bad);
    if (!gbk) {
        throw ToolError("路径里的“" + bad + "”不在 GBK 字符集里，易语言打不开。请把模块换个位置或改名。没有导入");
    }
    if (gbk->size() > kMaxPath) {
        throw ToolError("路径太长，易语言最多支持 255 个字节。没有导入");
    }
    return *gbk;
}

json AddModule(MainThread& main_thread, Workspace& workspace, const json& arguments) {
    const fs::path path = fs::path(FromUtf8(arguments.at("file_path").get<std::string>())).lexically_normal();
    const std::string gbk = ModuleFile(path);
    const auto imported = [&](const std::vector<modules::Module>& list) {
        return std::ranges::find_if(list, [&](const modules::Module& each) {
            return SamePath(fs::path(Wide(each.path)).lexically_normal().wstring(), path.wstring());
        });
    };
    {
        const auto list = Modules(main_thread);
        if (const auto found = imported(list); found != list.end()) {
            return {{"name", GbkToUtf8(found->name)},
                    {"path", GbkToUtf8(found->path)},
                    {"added", false},
                    {"note", "这个模块已经导入过了，没有修改"}};
        }
    }
    modules::Change change;
    const std::string backup =
        workspace.Modify([&] { change = main_thread.Call([&] { return modules::AddModule(gbk); }); });
    if (!change.done) {
        throw ToolError("IDE 没有接受这个模块，工程没有改动。" + PromptText(change.prompts) +
                        "常见原因：文件不是易模块、模块有密码、它用到的支持库没有勾选、和已导入的内容重名。"
                        "请让用户在 IDE 里手动导入一次看具体提示");
    }
    const auto list = Modules(main_thread);
    const auto found = imported(list);
    json result = {{"added", true}, {"path", ToUtf8(path.wstring())}};
    result["name"] = found != list.end() ? GbkToUtf8(found->name) : ToUtf8(path.stem().wstring());
    if (!change.prompts.empty()) {
        result["prompts"] = Prompts(change.prompts);
    }
    if (!backup.empty()) {
        result["backup"] = backup;
    }
    return result;
}

// 按路径、模块名称或文件名找，返回序号。
int FindModule(const std::vector<modules::Module>& list, const json& arguments) {
    const std::string name = arguments.value("name", "");
    const std::string file_path = arguments.value("file_path", "");
    if (name.empty() == file_path.empty()) {
        throw ToolError("name 和 file_path 给一个，只给一个");
    }
    std::vector<int> found;
    for (int i = 0; i < static_cast<int>(list.size()); ++i) {
        const fs::path path = fs::path(Wide(list[i].path)).lexically_normal();
        const bool same =
            name.empty()
                ? SamePath(path.wstring(), fs::path(FromUtf8(file_path)).lexically_normal().wstring())
                : SamePath(Wide(list[i].name), FromUtf8(name)) || SamePath(path.stem().wstring(), FromUtf8(name)) ||
                      SamePath(path.filename().wstring(), FromUtf8(name));
        if (same) {
            found.push_back(i);
        }
    }
    if (found.size() != 1) {
        std::string names;
        for (const modules::Module& module : list) {
            names += "\n" + GbkToUtf8(module.name) + "（" + GbkToUtf8(module.path) + "）";
        }
        throw ToolError(std::string(found.empty() ? "没有导入这个模块。" : "这个名称对应好几个模块，请改用 file_path。") +
                        "没有修改。已导入的模块：" + (names.empty() ? "无" : names));
    }
    return found.front();
}

json FindUses(Workspace& workspace, const std::unordered_set<std::string>& names, std::size_t& total) {
    json uses = json::array();
    total = 0;
    if (names.empty()) {
        return uses;
    }
    for (const Workspace::PageInfo& page : workspace.ListPages("").pages) {
        using project::PageType;
        if (page.type != PageType::kCode && page.type != PageType::kDataType && page.type != PageType::kGlobalVar &&
            page.type != PageType::kDllCommand) {
            continue;
        }
        const std::string text = workspace.ReadPage(page.name, 1, kWholePage).text;
        for (const SymbolUse& use : FindSymbolUses(text, names)) {
            if (++total <= kMaxUses) {
                json each = {{"page", page.name}, {"line", use.line}, {"name", use.name}};
                if (!use.sub.empty()) {
                    each["sub"] = use.sub;
                }
                uses.push_back(std::move(each));
            }
        }
    }
    return uses;
}

json RemoveModule(MainThread& main_thread, Workspace& workspace, const json& arguments) {
    const auto list = Modules(main_thread);
    const int index = FindModule(list, arguments);
    const modules::Module& module = list[index];

    // 移除以后模块里的名称就查不到了，所以先找引用。
    std::unordered_set<std::string> names;
    for (const std::string& name : main_thread.Call([&] { return modules::ModuleSymbols(index); })) {
        names.insert(GbkToUtf8(name));
    }
    std::size_t total = 0;
    json uses = FindUses(workspace, names, total);

    modules::Change change;
    const std::string backup = workspace.Modify([&] {
        change = main_thread.Call([&] {
            // 找引用期间用户可能增删过模块，序号对不上就不动。
            const auto now = modules::ListModules();
            if (index >= static_cast<int>(now.size()) || now[index].path != module.path) {
                throw project::Error(project::Error::Reason::kChanged, "模块列表刚刚变了，没有修改。请重试");
            }
            return modules::RemoveModule(index);
        });
    });
    if (!change.done) {
        throw ToolError("IDE 没有移除这个模块。" + PromptText(change.prompts) + "请让用户检查模块列表");
    }
    json result = {{"name", GbkToUtf8(module.name)}, {"path", GbkToUtf8(module.path)}, {"removed", true}};
    result["used_total"] = total;
    if (total > 0) {
        result["used_at"] = std::move(uses);
        result["note"] = "这些地方还在用移除掉的模块，编译会失败。改掉它们，或者用 add_module 把模块加回来";
    }
    if (!change.prompts.empty()) {
        result["prompts"] = Prompts(change.prompts);
    }
    if (!backup.empty()) {
        result["backup"] = backup;
    }
    return result;
}

// ---------------------------------------------------------------- 支持库

// 勾选支持库是用户的全局设置（注册表里，IDE 退出时按内存里的列表写回），IDE 没有提供勾选它的官方功能，
// 所以这里只查状态，没勾选时告诉用户怎么手动勾。
json CheckSupportLibrary(MainThread& main_thread, const json& arguments) {
    std::wstring wanted = FromUtf8(arguments.at("name").get<std::string>());
    if (wanted.size() > 4 && _wcsicmp(wanted.c_str() + wanted.size() - 4, L".fne") == 0) {
        wanted.resize(wanted.size() - 4);
    }
    if (wanted.empty() || wanted.find_first_of(L"\\/:*?\"<>|") != std::wstring::npos) {
        throw ToolError("name 是支持库的名称或文件名，例如“系统核心支持库”或 krnln");
    }
    for (const modules::LibraryRef& library : main_thread.Call(modules::LoadedLibraries)) {
        if (SamePath(Wide(library.file), wanted) || SamePath(Wide(library.name), wanted)) {
            return {{"name", GbkToUtf8(library.name)},
                    {"file", GbkToUtf8(library.file)},
                    {"available", true},
                    {"note", "这个支持库已经勾选，可以直接用"}};
        }
    }
    std::error_code ignored;
    const fs::path file = fs::path(IdePath()).parent_path() / L"lib" / (wanted + L".fne");
    const std::string name = ToUtf8(wanted);
    if (fs::is_regular_file(file, ignored)) {
        throw ToolError("支持库 " + name +
                        " 已安装但没有勾选。勾选是用户的全局设置，ELinker 不代改。请让用户在易语言菜单“工具 → "
                        "支持库配置”里勾选它并确定，然后再调用一次确认");
    }
    throw ToolError("易语言的 lib 目录里没有 " + name +
                    ".fne，已加载的支持库里也没有叫这个名字的。没有勾选的支持库只能用文件名（不带 .fne）查；"
                    "确实没有安装的话，要让用户先安装");
}

}  // namespace

std::vector<SymbolUse> FindSymbolUses(std::string_view page, const std::unordered_set<std::string>& names) {
    std::vector<SymbolUse> uses;
    std::string sub;
    int number = 0;
    while (!page.empty()) {
        ++number;
        const std::size_t end = page.find('\n');
        std::string_view line = page.substr(0, end);
        page.remove_prefix(end == std::string_view::npos ? page.size() : end + 1);

        const std::size_t indent = line.find_first_not_of(" \t\r");
        line.remove_prefix(indent == std::string_view::npos ? line.size() : indent);
        if (line.starts_with('.')) {
            const std::size_t space = line.find(' ');
            const std::string_view word = line.substr(1, space == std::string_view::npos ? space : space - 1);
            if (IsDeclaration(word)) {
                const std::string_view rest = space == std::string_view::npos ? std::string_view() : line.substr(space + 1);
                if (word == "子程序") {
                    sub = rest.substr(0, rest.find(','));
                } else if (word == "程序集" || word == "数据类型" || word == "DLL命令" || word == "全局变量") {
                    sub.clear();
                }
                line = TypeField(rest);
            }
        }
        std::vector<std::string> found;
        ScanCode(line, names, found);
        for (std::string& name : found) {
            uses.push_back({number, sub, std::move(name)});
        }
    }
    return uses;
}

std::string CheckModuleHeader(std::string_view head) {
    if (head.starts_with("CNWTEPRG")) {
        return {};
    }
    if (head.starts_with("WTLE")) {
        return "这个模块设了密码，导入时 IDE 会要用户输入密码，请让用户手动导入";
    }
    return "这个文件不是易模块";
}

std::vector<Tool> MakeModuleTools(MainThread& main_thread, std::shared_ptr<Workspace> workspace) {
    using namespace schema;
    const HWND ide_window = ide::MainWindow();
    const auto wrap = [&main_thread, ide_window](std::function<json(const json&)> work, bool writes) {
        return [&main_thread, ide_window, work = std::move(work), writes](int, const json& arguments) {
            RequireNotCompiling();
            if (writes) {
                RequireNoDialog(ide_window);
            }
            RequireSupportedIde();
            return Explain([&] {
                // 路径要先取，写入成功以后再去取，万一失败就会把成功报告成失败。
                const json project_path = ProjectPathOf(main_thread);
                json result = work(arguments);
                result["project_path"] = project_path;
                return result;
            });
        };
    };
    std::vector<Tool> tools = {
        {"list_modules", "列出模块和支持库",
         "列出当前工程导入的易模块（名称、完整路径、文件是否还在）和引用的支持库（loaded 为 false 表示没勾选或没安装，用到它的代码编译不过）。"
         "模块里有哪些子程序、参数怎么写，用 search_commands 查（library 填“模块”）。",
         wrap([&main_thread](const json&) { return ListModules(main_thread); }, false)},
        {"add_module", "导入模块",
         "给当前工程导入一个易模块（.ec），和用户在菜单里添加模块一样。已经导入过的不会重复导入。"
         "导入后用 search_commands 查它提供的子程序。IDE 弹出要做选择的提示时一律不同意并撤掉，报告失败。"
         "同一个模块换个位置的另一份 IDE 也照样导入，导入前先用 list_modules 看有没有同名的。"
         "不保存工程文件，用户可以撤销。",
         wrap([&main_thread, workspace](const json& arguments) {
             return AddModule(main_thread, *workspace, arguments);
         }, true),
         Object({{"file_path", Text("模块文件的完整路径")}}, {"file_path"}),
         false},
        {"remove_module", "移除模块",
         "从当前工程移除一个易模块（模块文件本身不动）。name 和 file_path 给一个。"
         "结果里 used_at 列出代码里还在用它的地方（按名称找的，可能有同名的误报，最多列 50 处，总数看 used_total）。"
         "移除不改代码，那些语句看上去和原来一样，但编译会报“名称未找到”之类的错误；"
         "把模块用 add_module 加回来就又能编译。不保存工程文件，用户可以撤销。",
         wrap([&main_thread, workspace](const json& arguments) {
             return RemoveModule(main_thread, *workspace, arguments);
         }, true),
         Object({{"name", Text("模块名称或文件名，和 list_modules 返回的一致")},
                 {"file_path", Text("模块的完整路径")}}),
         false, true},
        {"check_support_library", "查支持库是否可用",
         "查这个支持库是否已安装、已勾选、可用；没勾选时返回手动勾选的步骤，请转告用户。",
         wrap([&main_thread](const json& arguments) { return CheckSupportLibrary(main_thread, arguments); }, false),
         Object({{"name", Text("支持库名称（例如“数据操作支持一”）或文件名（例如 dp1）")}}, {"name"})},
    };
    return tools;
}
