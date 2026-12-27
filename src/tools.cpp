#include "app_data.h"
#include "arguments.h"
#include "tools.h"

#include <algorithm>
#include <iterator>

#include "code_tools.h"
#include "command_tool.h"
#include "compile_tool.h"
#include "debug_tool.h"
#include "export_tool.h"
#include "ide.h"
#include "ide/project.h"
#include "ide_info.h"
#include "text.h"
#include "tool_support.h"
#include "version.h"

using nlohmann::json;

namespace {

template <class Work>
auto OnMainThread(MainThread& main_thread, Work work) {
    RequireNotCompiling();
    return Explain([&] { return main_thread.Call(work); });
}

json ProjectPathJson(const std::wstring& window_title) {
    const auto path = ProjectPath(window_title);
    return path ? json(ToUtf8(*path)) : json(nullptr);
}

json EideInfo(MainThread& main_thread, int port) {
    const std::wstring title = OnMainThread(main_thread, [] { return ide::WindowTitle(ide::MainWindow()); });
    return JsonObject({{"pid", GetCurrentProcessId()},
            {"port", port},
            {"ide_path", ToUtf8(IdePath())},
            {"ide_sha256", IdeSha256()},
            {"ide_supported", project::Enable().empty()},
            {"plugin_version", kVersion},
            {"window_title", ToUtf8(title)},
            {"project_path", ProjectPathJson(title)}});
}

json PageInfo(MainThread& main_thread) {
    const auto [title, page] = OnMainThread(
        main_thread, [] { return std::pair(ide::WindowTitle(ide::MainWindow()), ide::CurrentPage()); });
    json info = JsonObject({{"project_path", ProjectPathJson(title)}, {"open", page.has_value()}, {"type", nullptr},
                 {"title", nullptr},                   {"caret_row", nullptr},     {"caret_col", nullptr}});
    if (page) {
        info["type"] = PageTypeName(page->type);
        info["title"] = ToUtf8(page->title);
        if (page->caret_row) {
            info["caret_row"] = *page->caret_row;
        }
        if (page->caret_col) {
            info["caret_col"] = *page->caret_col;
        }
    }
    return info;
}

}  // namespace

std::vector<Tool> MakeTools(MainThread& main_thread) {
    std::vector<Tool> tools = {
        {"get_current_eide_info", "当前易语言 IDE",
         "返回易语言 IDE 的信息：进程号、它自己的端口、主程序路径和能不能读写（ide_supported）、窗口标题、当前工程的完整路径。"
         "从共用的网关端口连接、开着几个易语言、又没给 project 时，改为返回全部易语言（ides）：进程号、端口、工程路径、状态"
         "（idle 空闲，compiling 正在编译，not_responding 界面没有响应）、哪些开着同一个工程（same_project_pids），"
         "以及操作它时 project 参数该写什么（project，照抄即可）。"
         "没有打开工程、工程没保存过或无法确定时，project_path 为 null。开始工作前先调用它，确认连的是正确的 IDE。",
         [&main_thread](int port, const json&) { return EideInfo(main_thread, port); }},
        {"get_current_page_info", "当前页面",
         "返回易语言 IDE 当前活动页面的信息：页面类型、标题、光标行列（IDE 报告的原值）和所属工程路径。"
         "没有打开页面时 open 为 false。取不到的字段为 null。"
         "caret_row 是 IDE 编辑器里的行号，和 read_page 的行号不是一套，不能当 start_line 用；要定位代码用 search_code 或 read_code_item。",
         [&main_thread](int, const json&) { return PageInfo(main_thread); }},
    };
    const auto workspace = std::make_shared<Workspace>(main_thread, ide::MainWindow(), BackupFolder());
    std::ranges::move(MakeCodeTools(main_thread, workspace), std::back_inserter(tools));
    tools.push_back(MakeCompileTool(main_thread, workspace));
    tools.push_back(MakeDebugTool(main_thread, workspace));
    tools.push_back(MakeCommandTool(main_thread));
    tools.push_back(MakeExportTool(main_thread));
    return tools;
}
