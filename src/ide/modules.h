#pragma once

#include <cstdint>
#include <string>
#include <vector>

// 当前工程引用的易模块和支持库：列出、导入、移除。导入和移除走官方功能号，和用户在菜单里做的是同一件事。
// 依据见 modules.cpp 开头。
//
// 全部只能在 IDE 主线程调用，出错抛 project::Error。名称和路径都是 IDE 里的 GBK 原文。
namespace modules {

struct Module {
    std::string name;  // 模块自己的工程名，程序树里显示的就是它
    std::string path;  // 完整路径
};

struct LibraryRef {
    std::string file;  // 例如 krnln
    std::string name;  // 例如“系统核心支持库”，取不到时为空
    bool loaded = true;
};

// 按编号判断一个声明是哪个模块带来的。
struct Owners {
    struct Range {
        std::uint32_t first;  // 编号去掉高 8 位的类别
        std::uint32_t count;
        int module;           // names 里的下标
    };
    std::vector<std::string> names;  // 各模块的名称，读不出来的是空串
    std::vector<Range> ranges;
    int Find(std::uint32_t id) const;  // 不属于任何模块时返回 -1
};
// 只读内存，不检查状态：调用者要先确认能访问，并放在 Protect 里。
Owners ReadOwners();

// 按 IDE 里的先后。
std::vector<Module> ListModules();
// 模块带进工程、别处能用名字引用的东西：子程序、类、数据类型、DLL 命令、全局变量、常量（常量带开头的 #）。
std::vector<std::string> ModuleSymbols(int index);
// 工程引用了哪些支持库（不一定都是代码真正用到的）。没勾选或没安装的 loaded 为 false。
std::vector<LibraryRef> ProjectLibraries();
// IDE 当前已经加载（即在“支持库配置”里勾选了）的支持库。
std::vector<LibraryRef> LoadedLibraries();

struct Change {
    bool done = false;                 // IDE 里的模块列表按要求变了，并且过程中没有拿不准的提示
    std::vector<std::string> prompts;  // IDE 弹出过的提示，已经自动回答：“提示文字 → 回答”
};

// 导入。没做成时模块列表和原来一样；确实改了又退不回去时抛 project::Error(kFailed)。
Change AddModule(const std::string& path);
Change RemoveModule(int index);

}  // namespace modules
