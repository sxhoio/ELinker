#pragma once

#include <memory>
#include <vector>

#include <nlohmann/json.hpp>

#include "ide/records.h"
#include "ide/workspace.h"
#include "main_thread.h"
#include "mcp.h"

// 读写常量、图片和声音的工具，字段含义见 docs/mcp-service.md。main_thread 必须比返回的工具活得久。
// workspace 要和读写代码的工具用同一个：写入排队、每次打开工程只备份一次都靠它。
std::vector<Tool> MakeRecordTools(MainThread& main_thread, std::shared_ptr<Workspace> workspace);

// 参数和结果的换算。单独拿出来是为了不开 IDE 也能测。
// write_constants 的 items。delete 和其他修改同时给出时抛 ToolError。
std::vector<records::ConstantEdit> ConstantEdits(const nlohmann::json& items);
nlohmann::json ConstantJson(const records::Constant& constant);
nlohmann::json ConstantsWrittenJson(const records::ConstantsWritten& written);
nlohmann::json ResourceJson(const records::Resource& resource);
// hash 对不上时返回给调用者的内容：现在的样子和 item_hash。
nlohmann::json RecordConflictJson(const Workspace::Conflict& conflict);
