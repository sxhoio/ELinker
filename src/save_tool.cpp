#include "save_tool.h"

#include "app_data.h"
#include "arguments.h"
#include "tool_support.h"

using nlohmann::json;

namespace {

constexpr WorkspaceTool kTools[] = {
    {"save_project", "保存工程",
     "把 IDE 里打开的工程保存到它原来的 .e 文件，和用户按 Ctrl+S 一样。"
     "只在编译或核验通过、并且用户明确要求保存时才调用；改完代码不要自己决定保存。"
     "用户要先在 ELinker 设置页的“状态”里勾选“允许 AI 保存工程”（默认不勾），没勾时会拒绝。"
     "保存前自动备份磁盘上的旧文件，路径在 backup 里；没保存成功时旧文件保持原样。"
     "had_changes 为 false 表示本来就没有未保存的修改，文件按当前内容重写了一遍。从没保存过的工程要用户先手动“另存为”。",
     R"({"additionalProperties":false,"type":"object","properties":{
       "expected_project_path":{"description":"以为正在保存的工程的完整路径，和实际打开的不一致就拒绝。建议给出，防止存错工程","type":"string"}}})",
     [](Workspace& workspace, const json& arguments) {
         return SaveJson(workspace.Save(arguments.value("expected_project_path", std::string())));
     },
     kChanges | kNeedsNoDialog},
};

}  // namespace

json SaveJson(const Workspace::SaveResult& saved) {
    json result = JsonObject({{"saved", true},
                              {"size", saved.size},
                              {"mtime", saved.mtime},
                              {"had_changes", saved.had_changes},
                              {"backup", OrNull(saved.backup)}});
    if (!saved.note.empty()) {
        result["note"] = saved.note;
    }
    return result;
}

Tool MakeSaveTool(MainThread& main_thread, const std::shared_ptr<Workspace>& workspace) {
    std::vector<Tool> tools;
    AddWorkspaceTools(tools, kTools, main_thread, workspace);
    Tool tool = std::move(tools.front());
    tool.call = [save = std::move(tool.call)](int port, const json& arguments) {
        // 每次都读磁盘：几个 IDE 共用一份设置，用户可能是在别的 IDE 里改的。
        // 出过严重错误时先说这件事：不能叫用户自己去保存。
        if (!project::CrashedIn() && !LoadConfig().allow_save) {
            throw ToolError("用户没有允许 AI 保存工程，没有保存，文件没有变。需要保存时，请让用户在 ELinker 设置页的“状态”里"
                            "勾选“允许 AI 保存工程”，或者自己按 Ctrl+S 保存。");
        }
        return save(port, arguments);
    };
    return tool;
}
