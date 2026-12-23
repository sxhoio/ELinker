#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "ide/form_plan.h"
#include "ide/form_reader.h"
#include "ide/rename.h"

// 按计划修改窗口。工具层不要直接用它，用 Workspace::EditForm 等。
//
// 做法是直接改内存里的组件记录，写 IDE 原生的撤销记录，再调用 IDE 撤销后用的刷新函数，设计器开没开着都一样。
// 都只能在主线程调用。
//
// 整个修改是一步撤销，提交后工程变为“已修改”。不打开也不切换设计器；用户撤销时 IDE 会打开这个窗口的设计器，和他自己改的一样。
// 抛 kBusy、kNoProject、kReadOnly、kNotFound、kChanged、kUnsupported 时工程没有任何改动；
// 抛 kFailed 时说明里写了有没有恢复；抛 kDisabled 时可能没能恢复，要让用户检查。
namespace project {

struct FormChange {
    std::uint32_t form = 0;       // 0 表示先新建一个窗口，名称是 new_name
    EditState state;              // 读取窗口之前的状态，对不上就抛 kChanged
    std::vector<FormStep> steps;
    FormContent content;          // 全部做完以后应当是这个样子。新建窗口时，窗口自己的编号写 kNewWindow
    std::string name;             // 全部做完以后窗口的名称，GBK
    std::string new_name;
};
constexpr std::uint32_t kNewWindow = 0xFFFFFFFE;

struct FormChanged {
    FormData data;                // 重新读到的窗口
    std::vector<int> references;  // 和 steps 里的 RenameItem、RenameSub 依次对应：代码里跟着改了几处，不包括声明自己
    std::vector<std::string> unclear;  // 见 RenameOutcome，UTF-8
    std::vector<std::string> notes;    // 改名和新建事件子程序带来的影响，见 RenameOutcome 和 BindResult，UTF-8
};
FormChanged WriteForm(const FormChange& change);

// 删除窗口。和 IDE 自己删除时一样，窗口程序集保留下来，变成普通程序集。content 是调用者以为的当前内容。
void RemoveForm(std::uint32_t form, const EditState& state);

// 新建窗口时的默认大小。这种工程不能有窗口时抛 kUnsupported。
struct FormSize {
    int width;
    int height;
};
FormSize DefaultFormSize();

// 窗口程序集里的全部子程序，assembly 为 0 时返回空。
std::vector<SubInfo> ListFormSubs(std::uint32_t assembly);

// IDE 接不接受这个名称。
bool IsValidName(const std::string& gbk);

}  // namespace project
