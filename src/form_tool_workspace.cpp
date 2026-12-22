// 把窗口工具接到 Workspace 上。只有这个文件碰 IDE，测试不编译它。
#include <utility>

#include "form_tool.h"
#include "ide.h"
#include "tool_support.h"

using nlohmann::json;

std::vector<Tool> MakeFormTools(MainThread& main_thread, std::shared_ptr<Workspace> workspace) {
    FormApi api;
    api.read = [workspace](const std::string& form, const std::vector<std::string>& components) {
        return workspace->ReadForm(form, components);
    };
    api.edit = [workspace](const std::string& form, const std::string& hash, const std::vector<forms::Edit>& edits,
                           bool dry_run) { return workspace->EditForm(form, hash, edits, dry_run); };
    api.add = [workspace](const forms::NewForm& form) { return workspace->AddForm(form); };
    api.remove = [workspace](const std::string& form, const std::string& hash) { return workspace->DeleteForm(form, hash); };
    api.hot_key = [workspace](std::uint32_t hot_key) { return workspace->HotKeyText(hot_key); };
    api.events = [workspace](const forms::View&, std::uint32_t type) {
        std::vector<FormEvent> events;
        for (forms::Event& event : workspace->ListFormEvents(type)) {
            events.push_back({std::move(event.name), std::move(event.parameters), std::move(event.result)});
        }
        return events;
    };

    std::vector<Tool> tools = MakeFormTools(std::move(api));
    const HWND ide_window = ide::MainWindow();
    for (Tool& tool : tools) {
        tool.call = [&main_thread, ide_window, writes = !tool.read_only, work = std::move(tool.call)](
                        int port, const json& arguments) {
            RequireNotCompiling();
            if (writes) {
                RequireNoDialog(ide_window);
            }
            RequireSupportedIde();
            return Explain([&] {
                // 路径要先取，写入成功以后再去取，万一失败就会把成功报告成失败。
                const json project_path = ProjectPathOf(main_thread);
                json result = work(port, arguments);
                result["project_path"] = project_path;
                return result;
            });
        };
    }
    return tools;
}
