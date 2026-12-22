#pragma once

#include <vector>

#include "main_thread.h"
#include "mcp.h"

// 对外提供的全部工具，字段含义见 docs/mcp-service.md。main_thread 必须比返回的工具活得久。
std::vector<Tool> MakeTools(MainThread& main_thread);
