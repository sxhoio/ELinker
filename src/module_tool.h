#pragma once

#include <memory>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "ide/workspace.h"
#include "main_thread.h"
#include "mcp.h"

// list_modules、add_module、remove_module、check_support_library，字段含义见 docs/mcp-service.md。
// main_thread 必须比返回的工具活得久。workspace 要和读写代码的工具用同一个：写入排队和备份靠它。
std::vector<Tool> MakeModuleTools(MainThread& main_thread, std::shared_ptr<Workspace> workspace);

// 以下单独拿出来是为了不开 IDE 也能测。文本都是 UTF-8。

struct SymbolUse {
    int line;          // 页里的行号，从 1 开始
    std::string sub;   // 所在的子程序，不在子程序里时为空
    std::string name;  // 用到的名称，常量带 #
};

// 在一页代码里找出用到了 names 里哪些名称。常量在 names 里带开头的 #。
// 跳过注释和文本型字面量；对象的成员（点号后面的）不算；声明行只看类型。同一行同一名称只记一次。
std::vector<SymbolUse> FindSymbolUses(std::string_view page, const std::unordered_set<std::string>& names);

// 文件开头是不是能当模块导入。不能时返回原因，能时返回空串。
std::string CheckModuleHeader(std::string_view head);
