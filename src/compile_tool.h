#pragma once

#include "main_thread.h"
#include "mcp.h"

// 编译工具，字段含义见 docs/mcp-service.md。在 IDE 主线程调用，main_thread 必须比返回的工具活得久。
Tool MakeCompileTool(MainThread& main_thread);
