#include "page_tool.h"

#include <utility>

#include "ide.h"
#include "tool_support.h"

using nlohmann::json;

namespace {

// 这次写入前新做了工程备份时，告诉调用者在哪。
void AddBackup(json& result, const Workspace::WriteResult& written) {
    if (!written.backup.empty()) {
        result["backup"] = written.backup;
    }
}

json AddPage(Workspace& workspace, const json& arguments) {
    const std::string name = arguments.at("name");
    return AddPageJson(name, workspace.AddPage(arguments.at("type") == "class", name, arguments.value("text", "")));
}

json DeletePage(Workspace& workspace, const json& arguments) {
    const std::string page = arguments.at("page");
    return DeletePageJson(page, workspace.DeletePage(page, arguments.at("base_hash")));
}

}  // namespace

json AddPageJson(const std::string& page, const Workspace::WriteResult& added) {
    json result = {{"page", page}};
    if (added.hash.empty()) {
        result["warning"] = "页面已经建好，但没能算出 hash。要改它先用 read_page 读取，不要重新新建。";
    } else {
        result["hash"] = added.hash;
    }
    AddBackup(result, added);
    return result;
}

json DeletePageJson(const std::string& page, const Workspace::WriteResult& deleted) {
    json result = {{"page", page}, {"deleted", true}};
    AddBackup(result, deleted);
    return result;
}

std::vector<Tool> MakePageTools(MainThread& main_thread, std::shared_ptr<Workspace> workspace) {
    using namespace schema;
    // 和读写工具一样：路径要先取，写入成功以后再去取，万一失败就会把成功报告成失败。
    const HWND ide_window = ide::MainWindow();
    const auto on_workspace = [&main_thread, workspace = std::move(workspace),
                               ide_window](json (*work)(Workspace&, const json&)) {
        return [&main_thread, workspace, ide_window, work](int, const json& arguments) {
            RequireNotCompiling();
            RequireNoDialog(ide_window);
            RequireSupportedIde();
            return Explain([&] {
                const json project_path = ProjectPathOf(main_thread);
                json result = work(*workspace, arguments);
                result["project_path"] = project_path;
                return result;
            });
        };
    };
    return {
        {"add_page", "新建页面",
         "新建一个普通程序集或类，返回它的名称和 hash。可以用 text 同时给出代码（程序集变量和子程序），格式和 read_page 的一致；"
         "“.程序集”行里的名称以 name 为准。新建的类会自动带上 _初始化 和 _销毁。"
         "text 里不能有被屏蔽的流程语句和全角空格，会被拒绝；需要时先不带 text 新建，再用 write_page 写入。"
         "不会打开新页，只修改 IDE 里的内容，不保存工程文件，用户可以撤销。",
         on_workspace(AddPage),
         Object({{"type", Choice({"assembly", "class"}, "assembly 是普通程序集，class 是类")},
                 {"name", Text("新页面的名称，不能和已有页面重名。汉字、字母、下划线开头，只能有汉字、字母、数字和下划线")},
                 {"text", Text("要同时写入的代码，默认为空")}},
                {"type", "name"}),
         false},
        {"delete_page", "删除页面",
         "删除一个普通程序集或类，连同里面的子程序；窗口程序集和固定表不能删。"
         "不会改其他页里对它的调用，要自己改，删之前可以先用 search_code 查谁在用。"
         "删掉的页不能用 restore_page 恢复，只能在 IDE 里撤销，或用工程备份。"
         "base_hash 和页面当前内容不一致时不删除，错误里带有最新的内容。",
         on_workspace(DeletePage),
         Object({{"page", Text("页面名称，和 list_pages 返回的完全一致")},
                 {"base_hash", Text("整页的 hash，来自最近一次读取或写入这一页的结果")}},
                {"page", "base_hash"}),
         false,
         true},  // destructive
    };
}
