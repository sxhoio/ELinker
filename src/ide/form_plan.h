#pragma once

#include <cstdint>
#include <functional>
#include <initializer_list>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "ide/form_reader.h"
#include "ide/form_values.h"
#include "ide/form_writer.h"

// 把 forms::Edit 换成要做的步骤：先在内存里的模型上按顺序执行，全部通过才得到计划，这时工程还没有任何改动。
// 不接触 IDE，要用支持库的地方通过 FormServices。在工作线程使用。
namespace project {

// 新增的组件和菜单先用不小于它的编号，写入时才换成真正的编号，见 WriteForm。
constexpr std::uint32_t kNewId = 0xF0000000;

// 一个窗口的全部组件和菜单应当是什么样子。记录里的活动组件指针都是 0，不比较。
struct FormContent {
    std::string comment;  // 窗口的备注，GBK
    std::vector<std::uint32_t> ids;
    std::vector<std::string> records;
    bool operator==(const FormContent&) const = default;
};
FormContent ContentOf(const FormData& data);

// 按顺序执行的步骤，文本都是 GBK。
struct ChangeContent {  // 改成这个样子
    FormContent content;
};
struct RenameItem {  // 改组件、菜单或窗口的名称
    std::uint32_t id;  // 0 表示窗口自己
    std::string old_name;
    std::string new_name;
};
struct RenameSub {  // 改窗口程序集里子程序的名称
    std::uint32_t sub;
    std::string new_name;
    bool event;  // 组件改名带来的，不是解绑
};
struct DeleteSub {
    std::uint32_t sub;
};
struct AddEventSub {
    std::uint32_t component;
    int event;
    std::string name;
};
using FormStep = std::variant<ChangeContent, RenameItem, RenameSub, DeleteSub, AddEventSub>;

struct FormPlan {
    std::vector<FormStep> steps;
    FormContent content;  // 全部做完以后应当是这个样子
    std::string name;     // 窗口的名称
    std::vector<std::pair<std::string, bool>> components;  // 改过的，bool 表示是新增的
    std::vector<std::string> removed;
    std::vector<std::string> kept_subs;
    std::vector<std::string> notes;       // UTF-8
    std::set<std::uint32_t> used;         // 用到的组件和菜单，用来判断冲突
    bool changes() const { return !steps.empty(); }
};

struct SubInfo {
    std::uint32_t id;
    std::string name;  // GBK
    bool empty;        // 没有代码、参数以外什么都没有
};

struct FormServices {
    std::function<ChangedData(const UnitData&, const std::vector<PropertyEdit>&)> change;
    std::function<std::vector<PropertyValue>(const UnitData&)> read;
    std::function<int(const UnitData&)> count_tabs;            // 选择夹有几个子夹
    std::function<std::string(const std::string& path)> load;  // 读一个文件。失败时抛异常
    std::function<bool(const std::string& name)> valid_name;   // IDE 接不接受这个名称，GBK
    // like、copy_from 里写的别的窗口，UTF-8。没有这个窗口时抛 PlanProblem 或返回空。
    std::function<std::optional<FormData>(const std::string& name)> other_form;
};

// 参数不对或做不到。what() 是给 AI 看的中文（UTF-8），已经说明是第几项。
struct PlanProblem : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// 把几段拼起来抛出 PlanProblem。拼接只写在一处，程序能小十几 KB。
[[noreturn]] void Refuse(std::initializer_list<std::string_view> parts);

struct PlanInput {
    const FormData& data;
    const ComponentClasses& classes;
    std::vector<SubInfo> subs;             // 窗口程序集里的全部子程序
    std::set<std::string> taken_names;     // 其他窗口和全部程序集的名称，已经用 names::Fold 转换，窗口改名时用
    const FormData* like = nullptr;        // 新建窗口时照着哪个，data 是新窗口刚建好的样子
    bool is_new = false;                   // 正在新建窗口
    int width = 0;                         // 新建窗口时指定的大小，0 表示不指定
    int height = 0;
};
// 失败抛 PlanProblem，也可能抛 FormServices 里的异常。
FormPlan PlanForm(const PlanInput& input, const std::vector<forms::Edit>& edits, const FormServices& services);

}  // namespace project
