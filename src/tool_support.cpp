#include "tool_support.h"

#include <algorithm>

#include "arguments.h"
#include "ide.h"
#include "ide/gbk.h"
#include "record_tool.h"

using nlohmann::json;

const char kMainThreadBusy[] =
    "IDE 正在忙：主线程 5 秒内没有响应，可能开着对话框，也可能正在编译或打开工程。这次请求已经作废，不会再执行。"
    "请稍后重试；如果一直这样，请让用户查看易语言窗口，关掉打开的对话框。";
const char kServiceStopping[] = "ELinker 正在停止服务。请让用户确认易语言没有关闭，并且允许 AI 工具连接。";

std::string Sentence(std::string text) {
    return text.ends_with("。") ? text : text + "。";
}

json OrNull(const std::string& text) {
    return text.empty() ? json(nullptr) : json(text);
}

void RequireSupportedIde() {
    const std::string& problem = project::Enable();
    if (!problem.empty()) {
        throw ToolError("ELinker 不能读写或编译这个 IDE 里的工程：" + Sentence(problem));
    }
}

void RequireNotCompiling() {
    if (const std::string busy = compile::Busy(); !busy.empty()) {
        throw ToolError(Sentence(busy));
    }
}

void RequireNoDialog(HWND ide_window) {
    if (!IsWindowEnabled(ide_window)) {
        throw ToolError("IDE 正开着对话框，这次没有执行。请让用户关掉对话框后重试。");
    }
}

json ProjectPathOf(MainThread& main_thread) {
    return OrNull(GbkToUtf8(main_thread.Call(project::GetState).path));
}

json PageJson(const Workspace::PageText& page) {
    const int end_line = page.start_line + static_cast<int>(std::ranges::count(page.text, '\n')) - 1;
    return JsonObject({{"page", page.name},
            {"text", page.text},
            {"hash", page.hash},
            {"total_lines", page.total_lines},
            {"start_line", page.start_line},
            {"end_line", end_line},
            {"next_line", end_line < page.total_lines ? json(end_line + 1) : json(nullptr)}});
}

json ItemJson(const Workspace::PageText& item) {
    return JsonObject({{"page", item.name},
            {"text", item.text},
            {"item_hash", item.hash},
            {"lines", std::ranges::count(item.text, '\n')},
            {"page_start_line", item.start_line}});
}

void ThrowConflict(const Workspace::Conflict& conflict) {
    json latest = conflict.is_item ? ItemJson(conflict.latest) : PageJson(conflict.latest);
    latest["error"] = Sentence(conflict.what());
    throw ToolError(conflict.what(), std::move(latest));
}

std::string Describe(const project::Error& error) {
    std::string text = Sentence(error.what());
    if (error.reason == project::Error::Reason::kNoProject) {
        text += "请让用户在易语言里打开工程后重试。";
    } else if (error.reason == project::Error::Reason::kDisabled || error.reason == project::Error::Reason::kFailed) {
        text += recovery::CrashAdvice();
    }
    return text;
}

void AddRecoveryWarning(json& result) {
    if (std::string warning = recovery::Warning(); !warning.empty()) {
        result["recovery_warning"] = std::move(warning);
    }
}

void ThrowProjectError(const project::Error& error) {
    throw ToolError(Describe(error));
}

void AddWorkspaceTools(std::vector<Tool>& tools, std::span<const WorkspaceTool> added, MainThread& main_thread,
                       const std::shared_ptr<Workspace>& workspace) {
    const HWND ide_window = ide::MainWindow();
    for (const WorkspaceTool& spec : added) {
        auto call = [&main_thread, workspace, ide_window, work = spec.work, flags = spec.flags](int, const json& arguments) {
            RequireNotCompiling();
            if (flags & kNeedsNoDialog) {
                RequireNoDialog(ide_window);
            }
            RequireSupportedIde();
            return Explain([&] {
                // 路径要先取：写入成功以后再去取，万一这一步失败，就会把成功报告成失败。
                const json project_path = ProjectPathOf(main_thread);
                try {
                    json result = work(*workspace, arguments);
                    result["project_path"] = project_path;
                    return result;
                } catch (const Workspace::Conflict& conflict) {
                    if (!(flags & kRecordConflict)) {
                        throw;
                    }
                    // 这里的“页”是一个常量或资源，不带代码页的行号字段。
                    json content = RecordConflictJson(conflict);
                    content["project_path"] = project_path;
                    throw ToolError(conflict.what(), std::move(content));
                }
            });
        };
        tools.push_back({spec.name, spec.title, spec.description, std::move(call), ParseJson(spec.input_schema),
                         !(spec.flags & kChanges), (spec.flags & kDestructive) != 0});
    }
}

void ThrowAsToolError() {
    try {
        throw;
    } catch (const MainThreadBusy&) {
        RequireNotCompiling();  // 等待期间才开始编译的，换成更明确的说明
        throw ToolError(kMainThreadBusy);
    } catch (const MainThreadStopped&) {
        throw ToolError(kServiceStopping);
    } catch (const project::Error& error) {
        ThrowProjectError(error);
    } catch (const Workspace::Conflict& conflict) {
        ThrowConflict(conflict);
    } catch (const Workspace::Problem& problem) {
        throw ToolError(Sentence(problem.what()));
    }
}

namespace schema {

json Text(const char* description) {
    return JsonObject({{"type", "string"}, {"description", description}});
}

json Flag(const char* description) {
    return JsonObject({{"type", "boolean"}, {"description", description}});
}

json Integer(int minimum, int maximum, const char* description) {
    return JsonObject({{"type", "integer"}, {"minimum", minimum}, {"maximum", maximum}, {"description", description}});
}

json Choice(std::vector<std::string> values, const char* description) {
    return JsonObject({{"type", "string"}, {"enum", std::move(values)}, {"description", description}});
}

json List(json items, int minimum, int maximum, const char* description) {
    return JsonObject({{"type", "array"},
            {"items", std::move(items)},
            {"minItems", minimum},
            {"maxItems", maximum},
            {"description", description}});
}

json Object(json properties, std::vector<std::string> required) {
    json object = JsonObject({{"type", "object"}, {"properties", std::move(properties)}, {"additionalProperties", false}});
    if (!required.empty()) {
        object["required"] = std::move(required);
    }
    return object;
}

}  // namespace schema
