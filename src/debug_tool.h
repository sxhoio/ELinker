#pragma once

#include <memory>

#include "ide/workspace.h"
#include "main_thread.h"
#include "mcp.h"

// debug：调试运行工程、读程序的输出，约定见 docs/mcp-service.md。在 IDE 主线程调用，main_thread 必须比返回的工具活得久。
// workspace 要和写入用的是同一个，启动也要编译，之前靠它留下恢复文件。
Tool MakeDebugTool(MainThread& main_thread, const std::shared_ptr<Workspace>& workspace);
