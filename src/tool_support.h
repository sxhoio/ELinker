#pragma once

#include <nlohmann/json.hpp>
#include <string>

#include "compile/compile.h"
#include "ide/project.h"
#include "ide/workspace.h"
#include "main_thread.h"
#include "mcp.h"

// 各个工具共用的部分：核对主程序、把底层错误换成给 AI 看的说明、拼参数的 JSON Schema。

// 末尾没有句号时补上，方便接着写下一句。
std::string Sentence(std::string text);
// 空串换成 null。
nlohmann::json OrNull(const std::string& text);

// 主程序不是核对过的版本，或者内部入口被改过时抛 ToolError。只能在工作线程调用：第一次要计算 SHA-256。
void RequireSupportedIde();
// 整页或其中一段：页面、内容、行号、hash。
nlohmann::json PageJson(const Workspace::PageText& page);
// 一个声明：页面、内容、行数、item_hash。它在整页里的行号叫 page_start_line，
// 不能叫 start_line：AI 会拿去当成 edit_code_item 的行号，函数长的时候就改错了行。
nlohmann::json ItemJson(const Workspace::PageText& item);
// 正在编译时抛 ToolError。编译期间主线程被占住，不必等 5 秒才知道。
void RequireNotCompiling();
// 开着对话框时抛 ToolError。写入和编译要用户先处理对话框，不等。
void RequireNoDialog(HWND ide_window);
// 当前工程的路径，没存过盘时为 null。
nlohmann::json ProjectPathOf(MainThread& main_thread);

extern const char kMainThreadBusy[];
extern const char kServiceStopping[];
// 错误里直接带上最新的内容，AI 不用再读一次。
[[noreturn]] void ThrowConflict(const Workspace::Conflict& conflict);
[[noreturn]] void ThrowProjectError(const project::Error& error);

// 执行 work，把底层抛出的各种错误换成 ToolError。
template <class Work>
auto Explain(Work work) {
    try {
        return work();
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

nlohmann::json Text(const char* description);
nlohmann::json Flag(const char* description);
nlohmann::json Integer(int minimum, int maximum, const char* description);
nlohmann::json Choice(std::vector<std::string> values, const char* description);
nlohmann::json List(nlohmann::json items, int minimum, int maximum, const char* description);
nlohmann::json Object(nlohmann::json properties, std::vector<std::string> required = {});

}  // namespace schema
