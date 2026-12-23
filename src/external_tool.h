#pragma once

#include <windows.h>

#include "main_thread.h"
#include "mcp.h"

// open_external_code，约定见 docs/mcp-service.md 的“1.4 版”。
// main_thread 必须比返回的工具活得久。cancel 置位后正在进行的解包立即中止，停止服务时不用等它。
Tool MakeExternalTool(MainThread& main_thread, HANDLE cancel);
