#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "ide/form_properties.h"
#include "ide/form_reader.h"

// 读取和修改窗口界面的接口用到的类型，函数在 Workspace 里（实现在 workspace_forms.cpp）：
//
//   forms::View    ReadForm(const std::string& form, const std::vector<std::string>& components);
//   forms::Written EditForm(const std::string& form, const std::string& hash, const std::vector<forms::Edit>& edits, bool dry_run);
//   forms::Written AddForm(const forms::NewForm& form);
//   forms::Written DeleteForm(const std::string& form, const std::string& hash);
//   std::vector<forms::Event> ListFormEvents(std::uint32_t type);   // 一种组件能绑定的事件，type 是 form_format::Item::type
//   std::string HotKeyText(std::uint32_t hot_key);                  // 菜单快捷键的整数换成“Ctrl+S”，0 是空文本
//
// 怎么用
//   1. 和 Workspace 的其他函数一样，只能在工作线程调用。会读 IDE 的部分由它们自己派到主线程，写入自动排队。
//   2. ReadForm 得到 hash → EditForm 带上它。一次调用里的全部 edits 要么都成功，要么都不改，合成一步撤销。
//      edits 按顺序执行，后面的可以用前面刚新增、刚改名的组件。
//   3. hash 对不上时，和这个 hash 当时的内容比较（记着最近读过的 8 份），edits 用到的组件都没有变就照常修改。
//      找不到那一份，或者用到的组件变了，抛 Workspace::Conflict：message 说明哪些组件变了，latest.hash 是最新的 hash，
//      latest.text 为空。要给 AI 看最新内容时再调用一次 ReadForm。
//   4. dry_run 为 true 时做完全部检查（包括在看不见的窗口里试改私有属性），不改工程，也不做备份。
//
// 名称都是 UTF-8，不区分英文大小写。“窗口自己”写窗口的名称，例如“_启动窗口”。
// 属性名和 ReadForm 得到的一样：固定属性是 kFixedProperties 里的那些，其余是支持库自己的。
// 支持库的属性和固定属性或前面的重名时，写成“可视@0”，0 是 project::PropertyInfo::index。
//
// 可能抛出的错误，what() 都是给 AI 看的中文（UTF-8）。除了下面说明的，抛出时工程没有任何改动
//   Workspace::Problem     参数不对或做不到，说明里有第几项、哪个组件、为什么：重名、名称不合法、没有这种组件或属性、
//                          值超出范围、父组件成环、父组件不能放组件、不在白名单里的自定义数据，等等。改了参数再试。
//   Workspace::Conflict    见上面第 3 条。
//   project::Error         reason 见 project.h：
//       kBusy              IDE 忙；或者设计器开着，用户正在拖动、框选或正在属性表里输入。稍后重试。
//       kReadOnly kNoProject kNotFound kUnsupported     同其他写入。
//       kFailed            IDE 执行失败。说明里写了有没有恢复；没说“没能恢复”就是恢复了。
//       kDisabled          中途发生了严重错误，以后不再访问 IDE，要让用户检查并重启 IDE。
//   MainThreadBusy、MainThreadStopped   原样来自 MainThread，工作没有执行。
//
// 写入的保证
//   - 成功表示重读过，每条记录都和要求的逐字节一致，其他组件、菜单、事件绑定没有变。
//   - 每次打开工程后的第一次写入之前先备份工程，和写代码时相同。
//   - 不打开也不切换设计器。设计器开着这个窗口时会跟着更新，选中的组件保持选中。400 个组件的窗口约停顿 0.1～0.2 秒。
//   - 用户按撤销时，IDE 会打开这个窗口的设计器，和撤销他自己在设计器里的修改一样。
namespace forms {

// 可以用 SetProperties 改的固定属性。“名称”用 Rename 改。
//   备注 左边 顶边 宽度 高度 标记 可视 禁止 鼠标指针 可停留焦点 停留顺序 锁定
// 菜单不能用 SetProperties 改，用 SetMenus。窗口自己只能改 备注 宽度 高度 左边 顶边 鼠标指针 标记 可视 禁止 和支持库的属性。

// 属性的值。每种属性接受的写法：
//   逻辑           bool，或文本“真”“假”
//   整数、小数     数值，或者写成文本的数值
//   选择           文本，写选项的名称，例如“居中”；或者选项的序号
//   颜色           文本“#RRGGBB”；允许时可以写“默认”“透明”
//   字体           文本“宋体, 9, 粗体, 斜体, 下划线, 删除线”，字号单位是磅；“默认”表示恢复默认
//   文本           文本
//   日期时间       文本“2026-12-23 01:02:03”
//   图片、图标、声音、鼠标指针   文本，写文件的完整路径，原样放进去；空文本表示去掉。鼠标指针也可以写系统指针的编号
//   列表项目、子夹  文本的列表。只支持核心库的
//   其他自定义数据  不能直接写，抛 Problem。可以用 copy_from 从同类组件原样复制。例外是第三方选择夹的“子夹管理”：
//                  IDE 自己分子夹的（高级选择夹）不能单独复制，只能整个复制；支持库自己分的（选择夹EX）里面已经有组件时不能换掉
// 扩展界面的“窗口EX”只能改属性，不能新增、删除和移动。
using Value = std::variant<bool, double, std::string, std::vector<std::string>>;
using Properties = std::vector<std::pair<std::string, Value>>;

struct Rect {
    int left = 0;
    int top = 0;
    int width = 0;
    int height = 0;
};

struct SetProperties {
    std::string component;
    Properties properties;           // 只写要改的，没写的保持不变
    std::string copy_from;           // 不为空时，先从这个同类组件复制 copy 里的属性，再设 properties。“窗口名.组件名”是别的窗口的
    std::vector<std::string> copy;   // 只能是支持库的属性。空表示全部支持库的属性（外观完全一样，文字也会一样）
};

struct AddComponent {
    std::string type;                // 组件类型的名称，例如“按钮”“按钮EX”。工程要已经引用它所在的支持库
    std::string name;                // 空表示自动取“类型 + 序号”，和 IDE 相同
    Rect rect;                       // 相对于父组件。功能组件（时钟等）的宽高不用填，固定是 32
    std::string parent;              // 空表示直接放在窗口上
    int tab = 0;                     // 父组件是选择夹时放在第几个子夹，从 1 数起，0 表示第 1 个
    Properties properties;
    std::string like;                // 不为空时，先复制这个同类组件的全部属性，位置和名称除外。type 可以留空。写法同 copy_from
};

// 连同里面的子组件一起删除。它们的事件子程序保留，名称放在 Written::kept_subs 里。
struct DeleteComponent {
    std::string component;
};

// 换父组件、换子夹或改叠放次序。没填的保持不变，位置的数值不变（仍然相对于父组件）。
struct MoveComponent {
    std::string component;
    std::optional<std::string> parent;  // 空文本表示直接放在窗口上
    std::optional<int> tab;             // 从 1 数起
    std::string above;                  // 放到这个组件的紧上面，它要和移动后的组件在同一个容器里
    bool to_top = false;                // 放到最上面
    bool to_bottom = false;             // 放到最下面
};

// 改组件、菜单或窗口自己的名称。代码里的引用和“_旧名_事件名”子程序一起改，见 Written::renamed。
struct Rename {
    std::string component;
    std::string new_name;
};

// 绑定事件，也就是在窗口程序集里新建名称和参数都正确的“_组件名_事件名”空子程序，用 edit_code_item 填内容。
// 已经绑定时不做任何事。同名的子程序已经存在但参数不对时抛 Problem。
struct BindEvent {
    std::string component;           // 组件、菜单或窗口自己
    std::string event;               // 事件的名称，例如“被单击”。菜单可以留空
};

// 解绑事件。易语言只按子程序的名称绑定，所以解绑就是给子程序改名或者删掉它。
struct UnbindEvent {
    std::string component;
    std::string event;
    std::string new_name;            // 子程序改成这个名称，内容和调用它的地方都保留。
                                     // 空表示删掉，只有子程序是空的才允许，否则抛 Problem，免得丢代码
};

struct Menu {
    std::string name;
    std::string title;               // “-”是分隔条
    int level = 0;                   // 0 是顶层，下一级是 1。比上一项最多大 1
    std::string hot_key;             // 例如“Ctrl+S”“F5”，空表示没有
    bool visible = true;
    bool enabled = true;
    bool checked = false;
    std::string old_name;            // 改名时填原来的名称，这样编号不变，代码里的引用也一起改。空表示和 name 相同
    bool selected = false;           // 绑定“被选择”事件，已经绑定时不做任何事。false 不解除绑定
};

// 用 menus 换掉整个窗口菜单，按显示的先后；空表示去掉菜单。名称（或 old_name）和现在的相同的菜单保留原来的编号。
// 去掉的菜单的事件子程序保留，名称放在 Written::kept_subs 里。
struct SetMenus {
    std::vector<Menu> menus;
};

using Edit = std::variant<SetProperties, AddComponent, DeleteComponent, MoveComponent, Rename, BindEvent, UnbindEvent, SetMenus>;

struct NewForm {
    std::string name;
    std::string like;                // 不为空时照着这个窗口新建：组件、菜单和属性都一样，不复制代码
    int width = 0;                   // 0 表示默认（或者和 like 一样）
    int height = 0;
    std::vector<Edit> edits;         // 建好以后接着做的修改，和新建合成一步撤销
};

// 读到的窗口。除 hash 外都是 GBK，格式见 form_reader.h 和 form_properties.h。
struct View {
    project::FormData data;
    project::Form form;
    project::FormProperties properties;  // 只含要求的组件
    std::string hash;                    // 整个窗口的 SHA-256：全部组件、菜单和事件绑定。设计器开没开着不影响它
};

struct EditedComponent {
    std::string name;                // 新的名称
    bool added;
};

struct RenamedName {
    std::string from;
    std::string to;
    bool is_sub;                     // 事件子程序，不是组件
    int references;                  // 代码里跟着改了几处
};

struct Written {
    std::string form;                // 窗口现在的名称
    std::string assembly;            // 窗口程序集的名称。新窗口在绑定第一个事件之前没有程序集，这时为空。
                                     // DeleteForm 时是保留下来的那个程序集：和在 IDE 里删除一样，它变成普通程序集，代码都在
    std::string hash;                // 写入后的 hash，dry_run 和 DeleteForm 时为空
    std::string backup;              // 这次写入前新做的工程备份的路径，没有新做时为空
    std::vector<EditedComponent> components;  // 改过或新增的组件和菜单，不含删掉的。要看新内容时把名称传给 ReadForm
    std::vector<std::string> removed;         // 删掉的组件和菜单，包括子组件
    std::vector<std::string> new_subs;        // 绑定事件时新建的子程序，在窗口程序集里
    std::vector<std::string> kept_subs;       // 组件删掉后留下来的事件子程序，不会再触发，由 AI 决定怎么处理
    std::vector<RenamedName> renamed;
    std::vector<std::string> notes;           // 其他要告诉 AI 的，例如支持库联动改了别的属性、还有地方提到旧名称
};

// 能绑定的一个事件，UTF-8。
struct Event {
    std::string name;
    std::string parameters;          // 例如“横向位置: 整数型, 纵向位置: 整数型”，没有参数时为空
    std::string result;              // 返回类型，没有时为空
};

// Workspace 用来判断冲突：最近读过的一份窗口，只记每个组件内容的哈希。
struct Version {
    std::string hash;
    std::map<std::uint32_t, std::uint64_t> items;  // 组件编号 → 内容的哈希，不含子组件表
};

// 固定属性的名称，按显示的先后。
inline constexpr const char* kFixedProperties[] = {"左边", "顶边", "宽度",       "高度",     "标记", "可视",
                                                   "禁止", "备注", "可停留焦点", "停留顺序", "锁定", "鼠标指针"};

}  // namespace forms
