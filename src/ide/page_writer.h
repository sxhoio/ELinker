#pragma once

#include <string>
#include <vector>

#include "ide/project.h"

// 修改 IDE 里的一页，等同于用户选中几个声明块、删掉、再粘贴新的，但不经过剪贴板，也不切换界面。
// 只替换有变化的声明块，其他子程序的编号、断点和其他页对它们的引用都不受影响。
//工具层不要直接用它，用 workspace.h。
namespace project {

// 一处替换：从第 first 个（从 0 数）开始去掉 removed 个声明，换成 text 里的 added 个。
struct BlockChange {
    int first = 0;
    int removed = 0;
    int added = 0;
    std::string text;  // GBK，以 \r\n 分行
    // IDE 的解析器不认被屏蔽的流程语句，所以 text 里写成没屏蔽的，写入后再屏蔽。
    // 这里是它们在 text 的全部流程语句里排第几，从 0 数起。
    std::vector<int> masked;
    bool empty() const { return removed == 0 && added == 0; }
};

struct PageChange {
    int var_count = 0;    // 改动前程序集变量的个数，只用于代码页
    int block_count = 0;  // 改动前子程序、数据类型、DLL 命令或全局变量的个数
    BlockChange vars;
    BlockChange blocks;
};

struct WriteResult {
    bool matched;      // false 表示 IDE 得到的内容和 wanted 不同，已经恢复成原来的内容
    std::string text;  // IDE 实际得到的整页内容
};

// 只能在主线程调用。change 由 code_text::PlanChange 得出，wanted 是希望得到的整页内容，都是 GBK。
// expected 是调用者以为的当前内容，对不上就抛 kChanged。
// 抛 kBusy、kNoProject、kReadOnly、kNotFound、kChanged、kUnsupported 时页面没有任何改动；
// 抛 kFailed 时可能没能恢复原文，抛 kDisabled 时中途发生了严重错误，都要让用户检查。
// 整个修改是一步撤销，提交后工程变为“已修改”。没打开的页不会被打开，打开着的页保持光标和滚动位置。
// 用户正在里面打字的声明不能换，抛 kBusy；同一页的其他声明可以。他停下几秒没有新动作，就不再算在打字。
WriteResult WritePage(PageId id, const std::string& expected, const PageChange& change, const std::string& wanted);

}  // namespace project
