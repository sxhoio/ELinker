#pragma once

#include <memory>
#include <nlohmann/json.hpp>
#include <span>
#include <string>
#include <vector>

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
// 出过严重错误时，接上怎么保住没存盘的改动。
std::string Describe(const project::Error& error);
// 没存盘的改动没能留进恢复文件时，在结果里加上 recovery_warning，说明原因。
void AddRecoveryWarning(nlohmann::json& result);
[[noreturn]] void ThrowProjectError(const project::Error& error);

// 在 catch 里调用：把正在处理的底层错误换成 ToolError 抛出，不认识的原样抛出。
[[noreturn]] void ThrowAsToolError();

// 执行 work，把底层抛出的各种错误换成 ToolError。
template <class Work>
auto Explain(Work work) {
    try {
        return work();
    } catch (...) {
        ThrowAsToolError();
    }
}

// 读写工程的工具写成静态表：用初始化列表直接拼 Tool 和参数的 JSON，每个工具要多占 1 KB 多的代码。
struct WorkspaceTool {
    const char* name;
    const char* title;
    const char* description;
    const char* input_schema;  // JSON 原文
    nlohmann::json (*work)(Workspace&, const nlohmann::json&);
    unsigned flags = 0;        // 下面几项
};
inline constexpr unsigned kChanges = 1;          // 不是只读
inline constexpr unsigned kNeedsNoDialog = 2;    // 开着对话框时不执行
inline constexpr unsigned kDestructive = 4;      // 会删掉内容
inline constexpr unsigned kRecordConflict = 8;   // hash 对不上时按常量和资源的格式报告

// 按表加到 tools 后面。每次调用先做各项检查，结果带上 project_path。
void AddWorkspaceTools(std::vector<Tool>& tools, std::span<const WorkspaceTool> added, MainThread& main_thread,
                       const std::shared_ptr<Workspace>& workspace);

namespace schema {

nlohmann::json Text(const char* description);
nlohmann::json Flag(const char* description);
nlohmann::json Integer(int minimum, int maximum, const char* description);
nlohmann::json Choice(std::vector<std::string> values, const char* description);
nlohmann::json List(nlohmann::json items, int minimum, int maximum, const char* description);
nlohmann::json Object(nlohmann::json properties, std::vector<std::string> required = {});

}  // namespace schema
