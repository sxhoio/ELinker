#pragma once

#include <chrono>
#include <functional>
#include <memory>
#include <nlohmann/json.hpp>
#include <vector>

#include "compile/compile.h"
#include "ide/workspace.h"
#include "main_thread.h"
#include "mcp.h"

// 编译工具，字段含义见 docs/mcp-service.md。在 IDE 主线程调用，main_thread 必须比返回的工具活得久。
// workspace 要和写入用的是同一个，编译以前靠它留下恢复文件。
Tool MakeCompileTool(MainThread& main_thread, const std::shared_ptr<Workspace>& workspace);

// 编译器需要的外部能力，debug 启动程序时也用。
compile::Host MakeCompileHost(MainThread& main_thread);
// 错误和警告的 JSON，警告的总数放进 warnings。
nlohmann::json DiagnosticsJson(const std::vector<compile::Diagnostic>& diagnostics, int& warnings);

// 编译工具依赖 IDE 的部分，测试时换成假的。
struct CompileBackend {
    // 检查现在能不能编译，返回工程路径。不能时抛 ToolError。在请求线程调用。
    std::function<nlohmann::json()> prepare;
    // 编译，做完才返回。在单独的线程调用。
    std::function<compile::Result(const compile::Request&)> run;
    // 一次调用最多等多久，到时间还没做完就先返回编号。
    std::chrono::milliseconds wait = std::chrono::seconds(20);
};
Tool MakeCompileTool(CompileBackend backend);
