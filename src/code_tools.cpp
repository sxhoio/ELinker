#include "code_tools.h"

#include <algorithm>
#include <iterator>
#include <memory>
#include <optional>

#include "app_data.h"
#include "form_tool.h"
#include "ide.h"
#include "ide/workspace.h"
#include "module_tool.h"
#include "page_tool.h"
#include "record_tool.h"
#include "tool_support.h"

using nlohmann::json;

namespace {

constexpr int kMaxDiffLines = 500;

// 写成 unified diff，不带上下文。
std::string DiffText(const std::vector<Workspace::Hunk>& hunks) {
    std::string text;
    int lines = 0;
    const auto append = [&](char mark, const std::vector<std::string>& changed) {
        for (const std::string& line : changed) {
            if (++lines <= kMaxDiffLines) {
                text += mark + line + "\n";
            }
        }
    };
    const auto range = [](int line, std::size_t count) { return std::to_string(line) + "," + std::to_string(count); };
    for (const Workspace::Hunk& hunk : hunks) {
        if (lines < kMaxDiffLines) {
            text += "@@ -" + range(hunk.old_line, hunk.removed.size()) + " +" + range(hunk.new_line, hunk.added.size()) +
                    " @@\n";
        }
        append('-', hunk.removed);
        append('+', hunk.added);
    }
    if (lines > kMaxDiffLines) {
        text += "（差异共 " + std::to_string(lines) + " 行，只列出前 " + std::to_string(kMaxDiffLines) + " 行）\n";
    }
    return text;
}

std::string JoinLines(const std::vector<std::string>& lines) {
    std::string text;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        text += (i ? "\n" : "") + lines[i];
    }
    return text;
}

// 改名的结果。没有的项不写。
json RenamedJson(const Workspace::Renamed& renamed) {
    json pages = json::array();
    int total = 0;
    for (const Workspace::Renamed::Page& page : renamed.pages) {
        pages.push_back({{"page", page.name}, {"count", page.count}});
        total += page.count;
    }
    json result = {{"pages", std::move(pages)}, {"total", total}};
    for (const Workspace::Renamed::Mention& mention : renamed.mentions) {
        result["mentions"].push_back({{"page", mention.page}, {"line", mention.line}, {"text", mention.text}});
    }
    if (renamed.mentions_total > 0) {
        result["mentions_total"] = renamed.mentions_total;
    }
    if (!renamed.unclear.empty()) {
        result["unclear"] = renamed.unclear;
    }
    if (!renamed.notes.empty()) {
        result["notes"] = renamed.notes;
    }
    return result;
}

json Written(const std::string& page, const Workspace::WriteResult& written, bool dry_run) {
    json result = {{"page", page},
            {"dry_run", dry_run},
            {"changed", !written.hunks.empty()},
            {"hash", written.hash},
            {"item_hash", OrNull(written.item_hash)},
            {"diff", DiffText(written.hunks)},
            {"snapshot_id", OrNull(written.snapshot_id)},
            {"backup", OrNull(written.backup)}};
    if (written.renamed) {
        result["renamed"] = RenamedJson(*written.renamed);
        result["page"] = written.renamed->page;
        if (dry_run) {
            result["hash"] = nullptr;  // 同一页别处的引用也会变，预计不了
        }
    }
    return result;
}

json ListPages(Workspace& workspace, const json& arguments) {
    json pages = json::array();
    for (const Workspace::PageInfo& page : workspace.ListPages(arguments.value("filter", "")).pages) {
        const bool has_text = page.type != project::PageType::kForm;
        json item = {{"name", page.name},
                     {"type", PageTypeName(static_cast<int>(page.type))},
                     {"rows", has_text ? json(page.rows) : json(nullptr)}};
        if (page.is_class) {
            item["is_class"] = true;
        }
        pages.push_back(std::move(item));
    }
    return {{"pages", std::move(pages)}};
}

json SearchCode(Workspace& workspace, const json& arguments) {
    Workspace::SearchOptions options;
    options.patterns = arguments.at("patterns").get<std::vector<std::string>>();
    options.page = arguments.value("page", "");
    options.case_insensitive = arguments.value("case_insensitive", false);
    options.context = arguments.value("context", 0);
    options.offset = arguments.value("offset", 0);
    options.limit = arguments.value("limit", 100);
    const Workspace::SearchResult found = workspace.Search(options);

    json matches = json::array();
    for (const Workspace::Match& match : found.matches) {
        json item = {{"page", match.page},
                     {"line", match.line},
                     {"sub", OrNull(match.sub)},
                     {"text", JoinLines(match.lines)}};
        if (options.context > 0) {
            item["first_line"] = match.first_line;
        }
        if (options.patterns.size() > 1) {
            for (const int index : match.patterns) {
                item["matched"].push_back(options.patterns[static_cast<std::size_t>(index)]);
            }
        }
        matches.push_back(std::move(item));
    }
    const int next = options.offset + static_cast<int>(matches.size());
    return {{"matches", std::move(matches)},
            {"total", found.total},
            {"next_offset", next < found.total ? json(next) : json(nullptr)}};
}

json ReadPage(Workspace& workspace, const json& arguments) {
    return PageJson(workspace.ReadPage(arguments.at("page"), arguments.value("start_line", 1),
                                       arguments.value("line_count", 1000)));
}

std::optional<int> Occurrence(const json& arguments) {
    return arguments.contains("occurrence") ? std::optional(arguments["occurrence"].get<int>()) : std::nullopt;
}

// 某一项找不到只标在这一项上；其他错误（IDE 正忙、没有工程等）对每一项都一样，整个请求失败。
json ReadCodeItem(Workspace& workspace, const json& arguments) {
    json items = json::array();
    for (const json& wanted : arguments.at("items")) {
        const std::string page = wanted.at("page");
        const std::string name = wanted.at("name");
        json item = {{"page", page}, {"name", name}};
        try {
            const json read = ItemJson(workspace.ReadItem(page, name, Occurrence(wanted)));
            for (const char* key : {"text", "item_hash", "lines", "page_start_line"}) {
                item[key] = read.at(key);
            }
        } catch (const Workspace::Problem& problem) {
            item["error"] = Sentence(problem.what());
        } catch (const project::Error& error) {
            if (error.reason != project::Error::Reason::kNotFound && error.reason != project::Error::Reason::kNoText) {
                throw;
            }
            item["error"] = Sentence(error.what());
        }
        items.push_back(std::move(item));
    }
    return {{"items", std::move(items)}};
}

json EditCodeItem(Workspace& workspace, const json& arguments) {
    if (arguments.contains("text") == arguments.contains("lines")) {
        throw ToolError("text 和 lines 必须给出一个，也只能给出一个：text 是整个替换，lines 是按行修改。");
    }
    const Workspace::ItemRef item = {arguments.at("page"), arguments.at("name"), Occurrence(arguments),
                                     arguments.at("item_hash")};
    const bool dry_run = arguments.value("dry_run", false);
    if (arguments.contains("text")) {
        return Written(item.page, workspace.ReplaceItem(item, arguments["text"], dry_run), dry_run);
    }
    std::vector<Workspace::LineEdit> edits;
    for (const json& edit : arguments["lines"]) {
        edits.push_back({edit.at("start"), edit.at("end"), edit.at("text")});
    }
    return Written(item.page, workspace.EditItem(item, edits, dry_run), dry_run);
}

json RenameItem(Workspace& workspace, const json& arguments) {
    const std::string new_name = arguments.at("new_name");
    const bool dry_run = arguments.value("dry_run", false);
    const Workspace::Renamed renamed = workspace.Rename(
        {arguments.at("page"), arguments.at("name"), arguments.value("member", ""), arguments.value("item_hash", "")}, new_name,
        dry_run);
    json result = RenamedJson(renamed);
    result["page"] = renamed.page;
    result["name"] = arguments.contains("member") ? arguments["name"] : json(new_name);
    result["dry_run"] = dry_run;
    result["item_hash"] = OrNull(renamed.item_hash);
    result["backup"] = OrNull(renamed.backup);
    return result;
}

json EditPage(Workspace& workspace, const json& arguments) {
    std::vector<Workspace::Edit> edits;
    for (const json& edit : arguments.at("edits")) {
        edits.push_back({edit.at("old_text"), edit.at("new_text"), edit.value("replace_all", false)});
    }
    const std::string page = arguments.at("page");
    const bool dry_run = arguments.value("dry_run", false);
    return Written(page, workspace.EditPage(page, edits, dry_run), dry_run);
}

json WritePage(Workspace& workspace, const json& arguments) {
    const std::string page = arguments.at("page");
    const bool dry_run = arguments.value("dry_run", false);
    return Written(page, workspace.WritePage(page, arguments.at("base_hash"), arguments.at("text"), dry_run), dry_run);
}

json RestorePage(Workspace& workspace, const json& arguments) {
    const std::string page = arguments.at("page");
    return Written(page, workspace.RestorePage(page, arguments.at("base_hash"), arguments.value("snapshot_id", "")),
                   false);
}

}  // namespace

const char* PageTypeName(int type) {
    switch (type) {
        case 1: return "code";
        case 2: return "data_type";
        case 3: return "global_var";
        case 4: return "dll";
        case 5: return "form";
        case 6: return "constant";
        case 7: return "picture";
        case 8: return "sound";
        default: return "unknown";
    }
}

std::vector<Tool> MakeCodeTools(MainThread& main_thread) {
    using namespace schema;
    const HWND ide_window = ide::MainWindow();
    const auto workspace = std::make_shared<Workspace>(main_thread, ide_window, BackupFolder());
    // 每个结果都带上工程路径，让 AI 能发现自己连错了 IDE，或者用户换了工程。
    // 路径要先取：写入成功以后再去取，万一这一步失败，就会把成功报告成失败。
    const auto on_workspace = [&main_thread, workspace, ide_window](json (*work)(Workspace&, const json&),
                                                                    bool writes = false) {
        return [&main_thread, workspace, ide_window, work, writes](int, const json& arguments) {
            RequireNotCompiling();
            if (writes) {
                RequireNoDialog(ide_window);
            }
            RequireSupportedIde();
            return Explain([&] {
                const json project_path = ProjectPathOf(main_thread);
                json result = work(*workspace, arguments);
                result["project_path"] = project_path;
                return result;
            });
        };
    };

    const json page = Text("页面名称，和 list_pages 返回的完全一致，例如“窗口程序集_启动窗口”“全局变量”");
    const json base_hash = Text("整页的 hash，来自最近一次读取或写入这一页的结果。和当前内容对不上就不会修改");
    const json name = Text("声明的名称，例如“_启动子程序”。不区分英文大小写");
    const json occurrence = Integer(1, 1'000'000, "有重名时取第几个，从 1 开始。有重名又没有给出时会报错并列出行号");
    const json dry_run = Flag("为 true 时只检查并返回差异，不写入。默认 false");
    constexpr bool kWrites = false;
    std::vector<Tool> tools = {
        {"list_pages", "列出页面",
         "列出当前工程的全部页面：程序集、类、窗口，以及“全局变量”“数据类型”“DLL命令”“常量”“图片”“声音”几张固定的表。"
         "每页给出名称、类型和 rows；is_class 为 true 的是类。rows 是 IDE 编辑器里的行数，只用来比较页的大小，"
         "和 read_page 的行数不同，准确行数看 read_page 的 total_lines。窗口（form）是设计界面，没有代码，rows 为 null，"
         "它的代码在对应的窗口程序集里。",
         on_workspace(ListPages),
         Object({{"filter", Text("只列出名称匹配的页面。* 代表任意多个字符，? 代表一个字符，不区分英文大小写")}})},
        {"search_code", "搜索代码",
         "在整个工程或部分页面里逐行查找文本，不支持正则表达式。返回命中的页面、行号、所在的子程序和内容，"
         "以及命中的总行数 total；还有更多结果时 next_offset 不为 null，用它作为 offset 继续取。"
         "给了多个文本时，命中任何一个都算，matched 说明是哪几个。给了 context 时，text 从第 first_line 行开始。",
         on_workspace(SearchCode),
         Object({{"patterns", List({{"type", "string"}}, 1, 16, "要查找的文本，1 到 16 个，每个都不能跨行")},
                 {"page", Text("只搜索名称匹配的页面，通配符同 list_pages 的 filter。默认搜索全部")},
                 {"case_insensitive", Flag("为 true 时不区分英文大小写。默认 false")},
                 {"context", Integer(0, 5, "同时返回命中行前后各几行，默认 0")},
                 {"offset", Integer(0, 1'000'000, "跳过前面多少个结果，默认 0")},
                 {"limit", Integer(1, 1000, "最多返回多少个结果，默认 100")}},
                {"patterns"})},
        {"read_page", "读取页面",
         "读取一页的代码。没有在 IDE 里打开的页也能读，不会切换用户正在看的页面。行号从 1 开始；"
         "没有读完时 next_line 不为 null，用它作为 start_line 继续读。hash 是整页内容的 SHA-256。"
         "读到的总是最新内容，包括用户刚刚打的字；只有输入法里还没上屏的字读不到。",
         on_workspace(ReadPage),
         Object({{"page", page},
                 {"start_line", Integer(1, 1'000'000, "从第几行开始，默认 1")},
                 {"line_count", Integer(1, 100'000, "最多读多少行，默认 1000")}},
                {"page"})},
        {"read_code_item", "读取声明",
         "读取一个或多个完整声明：子程序（含参数、局部变量和代码）、程序集变量、数据类型、DLL 命令、全局变量或常量。"
         "只看或只改几个子程序时用它，比读整页省；要看多个就一次给全。不确定在哪一页时先用 search_code 查找。"
         "items 按请求的顺序返回，某一项读不到时它只带 error，其他照常。"
         "item_hash 是这个声明的 SHA-256，用 edit_code_item 修改时要带上。lines 是它的行数，按行修改时从它的第一行数起为 1；"
         "page_start_line 是它的第一行在整页里的行号，不要用在 edit_code_item 里。",
         on_workspace(ReadCodeItem),
         Object({{"items", List(Object({{"page", page}, {"name", name}, {"occurrence", occurrence}}, {"page", "name"}),
                                1, 20, "要读的声明，1 到 20 个")}},
                {"items"})},
        {"edit_code_item", "修改一个声明",
         "修改一个子程序或其他声明，平时改代码首选它。先用 read_code_item 读取，再带上得到的 item_hash："
         "用 text 整个替换，或者用 lines 按行替换、插入、删除。只核对这个声明有没有变，同一页别处被用户改过不受影响，也不会丢。"
         "对不上时不会修改，错误里直接带有最新的内容和 item_hash。写入后会重新读取核对，IDE 没有按原样接受时自动恢复原文并报错。"
         "返回新的 item_hash（删掉时为 null）和差异 diff，行号从声明的第一行数起；snapshot_id 可以交给 restore_page 恢复整页。"
         "内容里声明的名称变了就当作改名，整个工程里用到它的地方一起更新，和这次修改合成一步撤销，不用再自己改别处；"
         "这时结果里有 renamed，说明见 rename_item。"
         "只修改 IDE 里的内容，不保存工程文件，用户可以撤销。IDE 会重新排版缩进等，空行按你给的内容保留。",
         on_workspace(EditCodeItem, true),
         Object({{"page", page},
                 {"name", name},
                 {"item_hash", Text("read_code_item 或上一次修改返回的 item_hash")},
                 {"occurrence", occurrence},
                 {"text", Text("整个声明的新内容，从“.子程序”那一行开始。为空时删除这个声明")},
                 {"lines", List(Object({{"start", Integer(1, 1'000'000, "第一行。从声明的第一行数起为 1，不是整页的行号")},
                                        {"end", Integer(0, 1'000'000, "最后一行，含。比 start 小 1 表示插在第 start 行前面")},
                                        {"text", Text("换成的内容，可以有几行。为空时删除这些行")}},
                                       {"start", "end", "text"}),
                                1, 100, "按行修改，1 到 100 组。行号都以修改前为准，不能重叠")},
                 {"dry_run", dry_run}},
                {"page", "name", "item_hash"}),
         kWrites},
        {"rename_item", "改名",
         "给子程序、类方法、程序集变量、全局变量、数据类型、DLL 命令、常量、程序集或类改名，所有用到的地方一起变，不用自己找。"
         "给了 member 时改的是它里面的参数、局部变量或成员。只改真正指向它的名称，文本、注释和别处的同名变量不动。"
         "整个改名是一步撤销；重名、不合法或会改变别处含义时拒绝，工程没有改动。"
         "返回改了哪些页、各几处（pages、total，含声明自己）；mentions 是文本和注释里还有旧名称的行，由你决定改不改；"
         "unclear 是本来就有错、看不出指向谁的语句，没有改；notes 是改名带来的影响，例如事件不再触发，要告诉用户。"
         "只是改名时用它，同时要改内容时直接用 edit_code_item。",
         on_workspace(RenameItem, true),
         Object({{"page", page},
                 {"name", Text("现在的名称。给程序集或类改名时就是页面名称")},
                 {"new_name", Text("新名称。以汉字、字母或下划线开头，只能有汉字、字母、数字和下划线")},
                 {"member", Text("要改名的参数、局部变量或数据类型成员。省略时给 name 自己改名")},
                 {"item_hash", Text("可选，read_code_item 返回的 item_hash。给了就先核对；页面里有同名的声明时必须给")},
                 {"dry_run", Flag("为 true 时只检查并返回会改几处，不写入。默认 false")}},
                {"page", "name", "new_name"}),
         kWrites},
        {"edit_page", "查找替换",
         "在一页的最新内容里查找替换，适合改几处零散的地方，不需要 hash。edits 按顺序执行，后一组看到的是前一组改过的内容；"
         "old_text 默认必须恰好出现一次，任何一组不符合就全部不执行。核对、恢复和返回的内容同 edit_code_item，"
         "diff 的行号是整页的。它不会更新别处的引用，改名用 rename_item。"
         "常量用 write_constants 改，图片和声音用 add_resource；窗口界面不能修改。",
         on_workspace(EditPage, true),
         Object({{"page", page},
                 {"edits", List(Object({{"old_text", Text("要替换的原文，可以跨行，缩进和标点要完全一致")},
                                        {"new_text", Text("替换成的内容，可以为空")},
                                        {"replace_all", Flag("为 true 时替换全部出现的地方。默认 false")}},
                                       {"old_text", "new_text"}),
                                1, 100, "要做的替换，1 到 100 组")},
                 {"dry_run", dry_run}},
                {"page", "edits"}),
         kWrites},
        {"write_page", "写入整页",
         "用新的内容替换整页，会覆盖整页，所以要核对整页的 hash。只在大范围重写时用，平时用 edit_code_item 和 edit_page。"
         "text 要包含完整的一页，格式和 read_page 返回的一致；程序集和类的“.程序集”那一行不能改。"
         "对不上时错误里带有最新的内容。它不会更新别处的引用，改名用 rename_item。其他同 edit_page。",
         on_workspace(WritePage, true),
         Object({{"page", page}, {"base_hash", base_hash}, {"text", Text("整页的新内容")}, {"dry_run", dry_run}},
                {"page", "base_hash", "text"}),
         kWrites},
        {"restore_page", "恢复页面",
         "把一页恢复到 ELinker 某次写入之前的内容。恢复本身也是一次写入，还可以再恢复回来。"
         "快照只保存在内存里，重新打开工程后就没有了。恢复到改名之前时，别处的引用不会跟着改回。",
         on_workspace(RestorePage, true),
         Object({{"page", page},
                 {"base_hash", base_hash},
                 {"snapshot_id", Text("写入时返回的 snapshot_id。默认恢复到最近一次写入之前")}},
                {"page", "base_hash"}),
         kWrites},
    };
    std::ranges::move(MakePageTools(main_thread, workspace), std::back_inserter(tools));
    std::ranges::move(MakeRecordTools(main_thread, workspace), std::back_inserter(tools));
    std::ranges::move(MakeModuleTools(main_thread, workspace), std::back_inserter(tools));
    std::ranges::move(MakeFormTools(main_thread, workspace), std::back_inserter(tools));
    return tools;
}
