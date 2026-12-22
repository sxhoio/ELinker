#pragma once

#include <memory>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "ide/workspace.h"
#include "main_thread.h"
#include "mcp.h"

// 新建和删除页面的工具，字段含义见 docs/mcp-service.md。main_thread 必须比返回的工具活得久。
// workspace 要和读写工具用同一个：写入排队、每次打开工程只备份一次都靠它。
std::vector<Tool> MakePageTools(MainThread& main_thread, std::shared_ptr<Workspace> workspace);

// 两个工具的结果（不含 project_path）。单独拿出来是为了不开 IDE 也能测。
nlohmann::json AddPageJson(const std::string& page, const Workspace::WriteResult& added);
nlohmann::json DeletePageJson(const std::string& page, const Workspace::WriteResult& deleted);
