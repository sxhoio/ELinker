#pragma once

#include <nlohmann/json.hpp>

#include "ide/commands.h"
#include "main_thread.h"
#include "mcp.h"

// search_commands 工具，字段含义见 docs/mcp-service.md。在 IDE 主线程调用，main_thread 必须比返回的工具活得久。
Tool MakeCommandTool(MainThread& main_thread);

// 把查到的内容整理成工具结果（不含 project_path）。单独拿出来是为了不开 IDE 也能测。
// 结果不超过两条时给完整说明，多了每条只给一行。
nlohmann::json CommandResultJson(const commands::Query& query, const commands::Result& result);
