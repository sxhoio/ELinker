#pragma once

#include <memory>
#include <vector>

#include "ide/workspace.h"
#include "main_thread.h"
#include "mcp.h"

// 读写代码的工具，字段含义见 docs/mcp-service.md。在 IDE 主线程调用，main_thread 必须比返回的工具活得久。
std::vector<Tool> MakeCodeTools(MainThread& main_thread, const std::shared_ptr<Workspace>& workspace);
// IDE 页面类型在结果里的名称，type 和 FN_GET_ACTIVE_WND_TYPE 的返回值相同。
const char* PageTypeName(int type);
