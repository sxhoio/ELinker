#pragma once

#include <memory>

#include "ide/workspace.h"
#include "main_thread.h"
#include "mcp.h"

// save_project，约定见 docs/mcp-service.md。main_thread 必须比返回的工具活得久。
Tool MakeSaveTool(MainThread& main_thread, const std::shared_ptr<Workspace>& workspace);

// 单元测试用。
nlohmann::json SaveJson(const Workspace::SaveResult& saved);
