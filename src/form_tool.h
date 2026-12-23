#pragma once

#include <functional>
#include <memory>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "ide/form_writer.h"
#include "main_thread.h"
#include "mcp.h"

class Workspace;

// read_form、edit_form、add_form、delete_form，字段含义见 docs/mcp-service.md 的“1.3 版”。
//
// 分成三块，除了 form_tool_workspace.cpp 都不碰 IDE，可以用手写数据测试：
//   form_tool_text.cpp  窗口 ⇄ 文本。读出来的写法就是修改时用的写法。
//   form_tool_edit.cpp  edit_form 的 JSON 参数 → forms::Edit。
//   form_tool.cpp       四个工具。

// 某种组件能绑定的一个事件，UTF-8。
struct FormEvent {
    std::string name;
    std::string parameters;  // 例如“横向位置: 整数型”，没有参数时为空
    std::string result;      // 返回类型，没有时为空
};

// 看过窗口的结构（view 里还没有属性）以后，说要读哪些组件自己的属性。
using ChooseComponents = std::function<std::vector<std::uint32_t>(const forms::View& view)>;

// 工具用到的底层功能。测试时换成手写的数据。
struct FormApi {
    // 只读 choose 挑出的组件自己的属性，一个都没挑就不读。其余内容总是全部给出，和属性是同一次读到的。
    std::function<forms::View(const std::string& form, const ChooseComponents& choose)> read;
    std::function<forms::Written(const std::string& form, const std::string& hash, const std::vector<forms::Edit>&,
                                 bool dry_run)>
        edit;
    std::function<forms::Written(const forms::NewForm&)> add;
    std::function<forms::Written(const std::string& form, const std::string& hash)> remove;
    // 菜单快捷键的整数换成“Ctrl+S”这样的写法。
    std::function<std::string(std::uint32_t)> hot_key;
    // 某种组件能绑定的事件。可以为空。
    std::function<std::vector<FormEvent>(const forms::View&, std::uint32_t type)> events;
};

std::vector<Tool> MakeFormTools(FormApi api);

// 接到真正的 IDE 上。main_thread 必须比返回的工具活得久。workspace 要和读写代码的工具用同一个。
std::vector<Tool> MakeFormTools(MainThread& main_thread, std::shared_ptr<Workspace> workspace);

namespace form_text {

enum class Detail {
    kOutline,  // 类型、名称、位置、标题和事件
    kNormal,   // 另加和默认值不同的属性
    kFull,     // 全部属性和能绑定的事件
};

struct Options {
    std::vector<std::string> components;  // 只看这几个（连同它们的上级）
    int depth = 0;                        // 0 表示不限。有 components 时是它们下面再看几层
    int offset = 0;                       // 从第几个组件行开始
    int limit = 200;                      // 最多几个组件行
    std::optional<Detail> detail;
};

struct Page {
    std::string text;
    int total = 0;  // 符合条件的组件行数，不含窗口自己和菜单
    std::optional<int> next_offset;
    Detail detail = Detail::kNormal;
};

// Render 按 options 写文本时要用到哪些组件自己的属性。只看 view 的 data 和 form。
// 和 Render 一样，数据不完整或者找不到 components 里的名称时抛 ToolError。
std::vector<std::uint32_t> Needed(const forms::View& view, const Options& options);

// 找不到 components 里的名称时抛 ToolError。
Page Render(const forms::View& view, const Options& options, const FormApi& api);

struct Parsed {
    int width = 0;  // 窗口行里的宽高，没有窗口行时为 0
    int height = 0;
    std::vector<forms::Edit> edits;
    std::vector<int> lines;            // 和 edits 一一对应，是从第几行来的
    std::vector<std::string> skipped;  // 文本里写不出来所以没有照搬的属性，例如图片
};

// 把 Render 的格式解析成新建窗口要做的修改。form 是新窗口的名称。写法不对时抛 ToolError，指明第几行。
Parsed Parse(std::string_view text, const std::string& form);

// 菜单部分：每行一项，缩进两个空格表示下一级。
std::vector<forms::Menu> ParseMenu(std::string_view text);

}  // namespace form_text

namespace form_edit {

// 解析 edit_form 的 edits。写法不对时抛 ToolError，指明第几个操作、哪个字段、应该怎么写。
std::vector<forms::Edit> Parse(const nlohmann::json& edits);

}  // namespace form_edit
