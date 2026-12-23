#pragma once

#include <string>
#include <vector>

#include "ide/commands.h"
#include "ide/modules.h"
#include "ide/records.h"
#include "main_thread.h"
#include "mcp.h"

// export_project，约定见 docs/mcp-service.md 的“工程导出”。main_thread 必须比返回的工具活得久。
Tool MakeExportTool(MainThread& main_thread);

// 导出文本的写法，单独拿出来是为了不开 IDE 也能测。全部是 UTF-8、以 \n 换行。
namespace export_text {

// 常量.txt。没有常量时返回空串。
std::string Constants(const std::vector<records::Constant>& constants);

struct Resource {
    std::string file;  // 导出的文件名
    std::string name;
    std::string format;
    std::size_t size;
    bool is_public;
    std::string comment;
    bool missing = false;  // 这次没能写出
};
// 图片或声音目录里的 清单.txt。
std::string Resources(const std::vector<Resource>& resources);

// 模块里的公开内容，按易语言声明的写法。没有内容时返回空串。
std::string Module(const std::string& name, const commands::ModuleContents& contents);

struct ModuleRef {
    std::string name;
    std::string path;
    bool exists;
    std::string file;  // 模块内容导出到的相对路径，没有时为空
};
// 引用.txt。libraries 里的名称是 UTF-8。
std::string References(const std::vector<modules::LibraryRef>& libraries, const std::vector<ModuleRef>& modules);

}  // namespace export_text
