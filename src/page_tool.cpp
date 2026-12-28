#include "arguments.h"
#include "page_tool.h"

#include <utility>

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

constexpr WorkspaceTool kTools[] = {
    {"add_page", "新建页面",
     "新建一个普通程序集或类，返回它的名称和 hash。可以用 text 同时给出代码（程序集变量和子程序），格式和 read_page 的一致；"
     "“.程序集”行里的名称以 name 为准，可在该行写基类、公开（仅类）和备注。新建的类会自动带上 _初始化 和 _销毁。"
     "text 里不能有被屏蔽的流程语句和全角空格，会被拒绝；需要时先不带 text 新建，再用 write_page 写入。"
     "不会打开新页，只修改 IDE 里的内容，不保存工程文件，用户可以撤销。",
     R"({"additionalProperties":false,"required":["type","name"],"type":"object","properties":{
       "name":{"description":"新页面的名称，不能和已有页面重名。汉字、字母、下划线开头，只能有汉字、字母、数字和下划线","type":"string"},
       "text":{"description":"要同时写入的代码，默认为空","type":"string"},
       "type":{"description":"assembly 是普通程序集，class 是类","enum":["assembly","class"],"type":"string"}}})",
     AddPage, kChanges | kNeedsNoDialog},
    {"delete_page", "删除页面",
     "删除一个普通程序集或类，连同里面的子程序；窗口程序集和固定表不能删。"
     "不会改其他页里对它的调用，要自己改，删之前可以先用 search_code 查谁在用。"
     "删掉的页不能用 restore_page 恢复，只能在 IDE 里撤销，或用工程备份。"
     "base_hash 和页面当前内容不一致时不删除，错误里带有最新的内容。",
     R"({"additionalProperties":false,"required":["page","base_hash"],"type":"object","properties":{
       "base_hash":{"description":"整页的 hash，来自最近一次读取或写入这一页的结果","type":"string"},
       "page":{"description":"页面名称，和 list_pages 返回的完全一致","type":"string"}}})",
     DeletePage, kChanges | kNeedsNoDialog | kDestructive},
};

}  // namespace

json AddPageJson(const std::string& page, const Workspace::WriteResult& added) {
    json result = JsonObject({{"page", page}});
    if (added.hash.empty()) {
        result["warning"] = "页面已经建好，但没能算出 hash。要改它先用 read_page 读取，不要重新新建。";
    } else {
        result["hash"] = added.hash;
    }
    if (!added.notes.empty()) {
        result["notes"] = added.notes;
    }
    AddBackup(result, added);
    return result;
}

json DeletePageJson(const std::string& page, const Workspace::WriteResult& deleted) {
    json result = JsonObject({{"page", page}, {"deleted", true}});
    AddBackup(result, deleted);
    return result;
}

std::vector<Tool> MakePageTools(MainThread& main_thread, std::shared_ptr<Workspace> workspace) {
    std::vector<Tool> tools;
    AddWorkspaceTools(tools, kTools, main_thread, workspace);
    return tools;
}
