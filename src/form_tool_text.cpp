#include <windows.h>
#include <commctrl.h>
#include <epl_sdk.h>

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>

#include "form_tool.h"
#include "ide/form_values.h"
#include "ide/gbk.h"

using project::FormItem;
using project::PropertyInfo;
using project::PropertyValue;

namespace form_text {
namespace {

constexpr std::size_t kLongValue = 200;  // 超过这么多字节的值，不指名查看时只写长度
constexpr int kBigForm = 120;            // 组件超过这个数，默认只给概要

bool SameName(std::string_view a, std::string_view b) {
    return a.size() == b.size() && _strnicmp(a.data(), b.data(), a.size()) == 0;
}

bool IsFixed(std::string_view name) {
    return std::ranges::any_of(forms::kFixedProperties, [&](const char* each) { return name == each; });
}

// ---------------------------------------------------------------- 值的写法

// 和 FormatProperty 的转义相同。
std::string Quote(std::string_view utf8) {
    std::string quoted = "\"";
    for (const char c : utf8) {
        switch (c) {
            case '"': quoted += "\\\""; break;
            case '\\': quoted += "\\\\"; break;
            case '\r': quoted += "\\r"; break;
            case '\n': quoted += "\\n"; break;
            case '\t': quoted += "\\t"; break;
            default: quoted += c; break;
        }
    }
    return quoted + "\"";
}

bool IsBlob(short type) {
    return type == UD_PIC || type == UD_ICON || type == UD_CURSOR || type == UD_MUSIC || type == UD_IMAGE_LIST ||
           type == UD_CUSTOMIZE;
}

std::string Bytes(std::size_t size) {
    return "（" + std::to_string(size) + "字节）";
}

std::string Date(double value) {
    SYSTEMTIME time{};
    if (!VariantTimeToSystemTime(value, &time)) {
        return "\"\"";
    }
    char text[32];
    std::snprintf(text, sizeof(text), "\"%04d-%02d-%02d %02d:%02d:%02d\"", time.wYear, time.wMonth, time.wDay, time.wHour,
                  time.wMinute, time.wSecond);
    return text;
}

// 属性值在文本里的写法，写回去时原样可用。
std::string ValueText(const PropertyInfo& info, const PropertyValue& value) {
    const std::string text = project::FormatProperty(info, value);
    if (info.type == UD_FONT) {
        return Quote(text);  // 里面有逗号和空格
    }
    if (info.type == UD_DATE_TIME) {
        return Date(value.real);
    }
    if (info.type == UD_PICK_INT || info.type == UD_PICK_SPEC_INT) {
        return text.find_first_of(" =\"[") == std::string::npos && !text.starts_with("（") ? text : Quote(text);
    }
    if (IsBlob(info.type)) {
        if (value.bytes.empty()) {
            // 图片组和支持库自己格式的数据不能直接写，空的也一样。
            const std::string name = GbkToUtf8(info.name);
            return name == "列表项目" || name == "子夹管理"                    ? "[]"
                   : info.type == UD_CUSTOMIZE || info.type == UD_IMAGE_LIST ? Bytes(0)
                                                                             : "\"\"";
        }
        return text.starts_with("[") ? text : Bytes(value.bytes.size());
    }
    return text;
}

bool SameValue(const PropertyInfo& info, const PropertyValue& value, const PropertyValue& original) {
    if (!original.known) {
        return value.bytes.empty() && value.number == 0 && value.real == 0;
    }
    if (value == original || IsBlob(info.type)) {
        return value == original;
    }
    // 字体名后面是没有初始化的内存，按写法比较。
    return ValueText(info, value) == ValueText(info, original);
}

// ---------------------------------------------------------------- 整理窗口

struct Node {
    const FormItem* item;
    int level;  // 直接放在窗口上是 1
    int parent;  // 在 nodes 里的位置，-1 表示窗口
};

class Window {
public:
    Window(const forms::View& view, const FormApi& api) : view_(view), api_(api) {
        const auto& items = view.form.components;
        for (std::size_t i = 1; i < items.size(); ++i) {
            by_id_.emplace(items[i].id, &items[i]);
        }
        for (const project::ComponentKind& kind : view.properties.kinds) {
            std::vector<std::string>& names = names_.emplace_back();
            for (const PropertyInfo& info : kind.properties) {
                // 和固定属性或前面的重名时带上序号，不管这一个写不写出来。
                std::string name = GbkToUtf8(info.name);
                const bool taken = IsFixed(name) || std::ranges::find(names, name) != names.end();
                names.push_back(taken ? name + "@" + std::to_string(info.index) : name);
            }
        }
        // 记录里靠前的在上层。这里倒过来列，写在后面的盖住前面的，和新建窗口时依次放上去的结果一样。
        std::set<std::uint32_t> seen;
        for (std::size_t i = items.size(); i-- > 1;) {
            if (items[i].parent == 0 || !by_id_.contains(items[i].parent)) {
                Add(items[i], 1, -1, seen);
            }
        }
        for (std::size_t i = items.size(); i-- > 1;) {  // 父子关系对不上的也要列出来
            if (!seen.contains(items[i].id)) {
                Add(items[i], 1, -1, seen);
            }
        }
    }

    const std::vector<Node>& nodes() const { return nodes_; }

    const project::ComponentType* Type(const FormItem& item) const {
        const auto found = view_.data.types.find(item.type);
        return found == view_.data.types.end() ? nullptr : &found->second;
    }

    std::string TypeName(const FormItem& item) const {
        const project::ComponentType* type = Type(item);
        return type && !type->name.empty() ? GbkToUtf8(type->name) : "未知组件";
    }

    // 组件自己的某个属性，读不到时为空。
    std::optional<std::pair<const PropertyInfo*, const PropertyValue*>> Property(const FormItem& item,
                                                                                 std::string_view name) const {
        const auto* kind = Kind(item);
        const auto* values = Values(item);
        for (std::size_t i = 0; kind && values && i < kind->properties.size() && i < values->values.size(); ++i) {
            if (GbkToUtf8(kind->properties[i].name) == name && values->values[i].known) {
                return std::pair{&kind->properties[i], &values->values[i]};
            }
        }
        return std::nullopt;
    }

    // 子夹的标题，读不到时为空。
    std::string TabTitle(const FormItem& tabs, int tab) const {
        const auto property = Property(tabs, "子夹管理");
        if (!property) {
            return {};
        }
        const std::string list = ValueText(*property->first, *property->second);
        int index = 0;
        for (std::size_t i = 0; i < list.size(); ++i) {
            if (list[i] != '"') {
                continue;
            }
            std::size_t end = i + 1;
            while (end < list.size() && list[end] != '"') {
                end += list[end] == '\\' ? 2 : 1;
            }
            if (index++ == tab) {
                return list.substr(i, end - i + 1);
            }
            i = end;
        }
        return {};
    }

    std::string Events(std::uint32_t id) const {
        std::string events;
        for (const project::FormBinding& binding : view_.data.bindings) {
            if (binding.component == id && !binding.event_name.empty()) {
                events += (events.empty() ? " 事件:" : ",") + GbkToUtf8(binding.event_name);
            }
        }
        return events;
    }

    // 组件或窗口自己的一行，不含缩进。
    std::string Line(const FormItem& item, const std::string& head, const std::string& comment, Detail detail) const {
        const project::ComponentType* type = Type(item);
        const bool window = &item == &view_.form.components.front();
        std::string line = head + " " + std::to_string(item.left) + "," + std::to_string(item.top) + "," +
                           std::to_string(item.width) + "," + std::to_string(item.height);
        if (detail != Detail::kOutline) {
            Common(line, item, comment, window ? nullptr : type, window, detail);
        }
        Own(line, item, detail);
        line += Events(item.id);
        if (!window && std::ranges::find(view_.properties.unreadable, item.id) != view_.properties.unreadable.end()) {
            line += " （属性读不到）";
        }
        return line;
    }

    // 能绑定的事件，一行。没有时为空。每种组件只列一次，参数也只写一次：通用事件有十几个，每个组件都写全会有一千多字。
    std::string Available(const FormItem& item) const {
        const auto [first, added] = listed_types_.try_emplace(item.type);
        if (!added) {
            return first->second.empty() ? std::string() : "可绑定: 同" + first->second;
        }
        std::string text;
        for (const FormEvent& event : api_.events ? api_.events(view_, item.type) : std::vector<FormEvent>()) {
            const std::string whole = event.name + "(" + event.parameters + ")" + (event.result.empty() ? "" : "→" + event.result);
            const bool known = !listed_events_.insert(whole).second && !event.parameters.empty();
            text += (text.empty() ? "可绑定: " : ", ") + (known ? event.name : whole);
        }
        if (!text.empty()) {
            first->second = GbkToUtf8(item.name);
        }
        return text;
    }

private:
    void Add(const FormItem& item, int level, int parent, std::set<std::uint32_t>& seen) {
        if (!seen.insert(item.id).second) {
            return;
        }
        const int index = static_cast<int>(nodes_.size());
        nodes_.push_back({&item, level, parent});
        // 子组件也是靠前的在上层。选择夹的子组件表按子夹排，用 0 隔开。
        for (auto tab = item.children.begin(); tab != item.children.end();) {
            const auto end = std::find(tab, item.children.end(), 0u);
            for (auto child = end; child != tab;) {
                if (const auto found = by_id_.find(*--child); found != by_id_.end()) {
                    Add(*found->second, level + 1, index, seen);
                }
            }
            tab = end == item.children.end() ? end : end + 1;
        }
    }

    const project::ComponentKind* Kind(const FormItem& item) const {
        const auto found = std::ranges::find(view_.properties.kinds, item.type, &project::ComponentKind::type);
        return found == view_.properties.kinds.end() ? nullptr : &*found;
    }

    const project::ComponentProperties* Values(const FormItem& item) const {
        const auto found = std::ranges::find(view_.properties.components, item.id, &project::ComponentProperties::id);
        return found == view_.properties.components.end() ? nullptr : &*found;
    }

    // type 是组件的类型，窗口自己和认不出的组件为空。
    void Common(std::string& line, const FormItem& item, const std::string& comment, const project::ComponentType* type,
                bool window, Detail detail) const {
        const bool full = detail == Detail::kFull;
        if (!comment.empty() || full) {
            line += " 备注=" + Quote(GbkToUtf8(comment));
        }
        if (!item.tag.empty() || full) {
            line += " 标记=" + Quote(GbkToUtf8(item.tag));
        }
        // 时钟这类功能组件没有外形，状态位没有意义。
        if (!type || !type->invisible) {
            const auto flag = [&](const char* name, std::uint32_t bit, bool usual) {
                const bool value = (item.state & bit) != 0;
                if (value != usual || full) {
                    line += std::string(" ") + name + "=" + (value ? "真" : "假");
                }
            };
            flag("可视", form_format::kVisible, true);
            flag("禁止", form_format::kDisabled, false);
            if (!window) {  // 窗口自己没有这几个属性
                flag("可停留焦点", form_format::kTabStop, !type || type->tab_stop);
                flag("锁定", form_format::kLocked, false);
                if (full) {
                    line += " 停留顺序=" + std::to_string(item.tab_index);
                }
            }
        }
        // 4 字节的是系统指针的编号，0 是默认；更长的是光标文件的内容。
        if (std::int32_t number = 0; item.cursor.size() <= sizeof(number)) {
            std::memcpy(&number, item.cursor.data(), item.cursor.size());
            if (number != 0 || full) {
                line += " 鼠标指针=" + std::to_string(number);
            }
        } else {
            line += " 鼠标指针=" + Bytes(item.cursor.size());
        }
    }

    void Own(std::string& line, const FormItem& item, Detail detail) const {
        const auto* kind = Kind(item);
        const auto* values = Values(item);
        if (!kind || !values) {
            return;
        }
        const std::vector<std::string>& names = names_[static_cast<std::size_t>(kind - view_.properties.kinds.data())];
        for (std::size_t i = 0; i < kind->properties.size() && i < values->values.size(); ++i) {
            const PropertyInfo& info = kind->properties[i];
            const std::string& name = names[i];
            const PropertyValue& value = values->values[i];
            if ((info.state & (UW_ONLY_READ | UW_CANNOT_INIT | UW_IS_HIDED)) || !value.known) {
                continue;
            }
            const bool original = i < kind->defaults.size() && SameValue(info, value, kind->defaults[i]);
            if (detail == Detail::kOutline ? name != "标题" || original : detail == Detail::kNormal && original) {
                continue;
            }
            // 支持库自己格式的数据，平时看了没有用。
            if (detail == Detail::kNormal && info.type == UD_CUSTOMIZE && !value.bytes.empty() &&
                ValueText(info, value).starts_with("（")) {
                continue;
            }
            std::string text = ValueText(info, value);
            if (detail != Detail::kFull && text.size() > kLongValue) {
                text = "（太长，共" + std::to_string(text.size()) + "字节）";
            }
            line += " " + name + "=" + text;
        }
    }

    const forms::View& view_;
    const FormApi& api_;
    std::map<std::uint32_t, const FormItem*> by_id_;
    std::vector<Node> nodes_;
    std::vector<std::vector<std::string>> names_;  // 每种组件自己的属性写成什么名称，和 properties.kinds 一一对应
    mutable std::map<std::uint32_t, std::string> listed_types_;  // 列过可绑定事件的组件类型 → 列在哪个组件下面
    mutable std::set<std::string> listed_events_;                 // 写过参数的事件
};

// 有下级的菜单点了只是展开，分隔条点不到，绑了也不会触发。
bool CanBeChosen(const std::vector<FormItem>& menus, std::size_t index) {
    return menus[index].title != "-" && (index + 1 == menus.size() || menus[index + 1].level <= menus[index].level);
}

void AddMenus(std::string& text, const forms::View& view, const FormApi& api,
              const std::set<std::uint32_t>* only, Detail detail) {
    bool header = false;
    std::string available;  // 菜单只有一个事件
    if (detail == Detail::kFull && api.events && !(only ? only->empty() : view.form.menus.empty())) {
        if (const std::vector<FormEvent> events = api.events(view, form_format::kMenuType); !events.empty()) {
            available = "可绑定: " + events.front().name + "()\n";
        }
    }
    for (std::size_t i = 0; i < view.form.menus.size(); ++i) {
        const FormItem& menu = view.form.menus[i];
        if (only && !only->contains(menu.id)) {
            continue;
        }
        if (!header) {
            text += "  菜单\n";
            header = true;
        }
        text += std::string(4 + 2 * static_cast<std::size_t>(std::max(menu.level, 0)), ' ') + GbkToUtf8(menu.name) + " " +
                Quote(GbkToUtf8(menu.title));
        if (menu.hot_key) {
            text += " 快捷键=" + (api.hot_key ? api.hot_key(menu.hot_key) : "#" + std::to_string(menu.hot_key));
        }
        if (menu.state & form_format::kMenuHidden) {
            text += " 可视=假";
        }
        if (menu.state & form_format::kMenuDisabled) {
            text += " 禁止=真";
        }
        if (menu.state & form_format::kMenuChecked) {
            text += " 选中=真";
        }
        if (std::ranges::find(view.data.bindings, menu.id, &project::FormBinding::component) != view.data.bindings.end()) {
            text += " 事件:被选择";
        }
        text += "\n";
        if (!available.empty() && CanBeChosen(view.form.menus, i)) {
            text += std::string(6 + 2 * static_cast<std::size_t>(std::max(menu.level, 0)), ' ') + available;
            if (!only) {
                available.clear();  // 没有指名时菜单可能很多，都一样，只写一次
            }
        }
    }
}

// 按 options 这一次写哪些行。Render 和 Needed 用的是同一份。
struct Choice {
    std::vector<char> selected;  // 按条件要看的
    std::vector<char> shown;     // 其中这一批写出来的
    std::vector<char> context;   // 为了看出层级带上的上级
    std::set<std::uint32_t> menus;
    bool wants_window = false;
    std::size_t begin = 0;
    Page page;  // 除 text 外都填好
};

Choice Choose(const forms::View& view, const Window& window, const Options& options) {
    const auto& nodes = window.nodes();
    const std::string form_name = GbkToUtf8(view.data.name);

    Choice choice{std::vector<char>(nodes.size(), 0), std::vector<char>(nodes.size(), 0), std::vector<char>(nodes.size(), 0)};
    auto& [selected, shown, context, menus, wants_window, begin, page] = choice;
    wants_window = options.components.empty();
    if (options.components.empty()) {
        for (std::size_t i = 0; i < nodes.size(); ++i) {
            selected[i] = options.depth == 0 || nodes[i].level <= options.depth;
        }
    } else {
        std::vector<int> below(nodes.size(), -1);  // 在指名组件下面第几层
        std::string missing;
        for (const std::string& name : options.components) {
            bool found = false;
            if (SameName(name, form_name)) {
                wants_window = found = true;
            }
            for (const FormItem& menu : view.form.menus) {
                if (SameName(name, GbkToUtf8(menu.name))) {
                    menus.insert(menu.id);
                    found = true;
                }
            }
            for (std::size_t i = 0; i < nodes.size(); ++i) {
                if (SameName(name, GbkToUtf8(nodes[i].item->name))) {
                    below[i] = 0;
                    found = true;
                }
            }
            if (!found) {
                missing += (missing.empty() ? "" : "、") + name;
            }
        }
        if (!missing.empty()) {
            throw ToolError("窗口 " + form_name + " 里没有这些组件或菜单：" + missing +
                            "。不带 components 调用一次 read_form 看全部名称");
        }
        for (std::size_t i = 0; i < nodes.size(); ++i) {  // 上级排在前面
            const int parent = nodes[i].parent;
            if (below[i] != 0 && parent >= 0 && below[static_cast<std::size_t>(parent)] >= 0 &&
                below[static_cast<std::size_t>(parent)] < options.depth) {
                below[i] = below[static_cast<std::size_t>(parent)] + 1;
            }
            selected[i] = below[i] >= 0;
        }
    }

    std::vector<std::size_t> listed;
    for (std::size_t i = 0; i < nodes.size(); ++i) {
        if (selected[i]) {
            listed.push_back(i);
        }
    }
    page.total = static_cast<int>(listed.size());
    page.detail = options.detail ? *options.detail
                  : !options.components.empty()      ? Detail::kFull
                  : page.total > kBigForm            ? Detail::kOutline
                                                     : Detail::kNormal;

    begin = std::min<std::size_t>(static_cast<std::size_t>(std::max(options.offset, 0)), listed.size());
    const std::size_t end = std::min(listed.size(), begin + static_cast<std::size_t>(std::max(options.limit, 1)));
    if (end < listed.size()) {
        page.next_offset = static_cast<int>(end);
    }
    for (std::size_t k = begin; k < end; ++k) {
        shown[listed[k]] = 1;
        for (int i = nodes[listed[k]].parent; i >= 0; i = nodes[static_cast<std::size_t>(i)].parent) {
            context[static_cast<std::size_t>(i)] = 1;
        }
    }
    return choice;
}

}  // namespace

std::vector<std::uint32_t> Needed(const forms::View& view, const Options& options) {
    if (view.form.components.empty()) {
        throw ToolError("这个窗口的数据不完整，不能读取");
    }
    const FormApi none;
    const Window window(view, none);
    const auto& nodes = window.nodes();
    const Choice choice = Choose(view, window, options);
    std::set<std::uint32_t> needed;
    if (choice.wants_window && choice.begin == 0) {
        needed.insert(view.form.components.front().id);
    }
    for (std::size_t i = 0; i < nodes.size(); ++i) {
        if (!choice.shown[i] && !choice.context[i]) {
            continue;
        }
        if (choice.shown[i]) {
            needed.insert(nodes[i].item->id);
        }
        // 子夹行的标题在选择夹的属性里，选择夹自己只带一笔（续）时也要读。
        if (nodes[i].parent >= 0 && nodes[i].item->tab >= 0) {
            const FormItem& parent = *nodes[static_cast<std::size_t>(nodes[i].parent)].item;
            if (const project::ComponentType* type = window.Type(parent); type && type->tabs) {
                needed.insert(parent.id);
            }
        }
    }
    return {needed.begin(), needed.end()};
}

Page Render(const forms::View& view, const Options& options, const FormApi& api) {
    if (view.form.components.empty()) {
        throw ToolError("这个窗口的数据不完整，不能读取");
    }
    const Window window(view, api);
    const auto& nodes = window.nodes();
    const FormItem& self = view.form.components.front();
    const std::string form_name = GbkToUtf8(view.data.name);
    auto [selected, shown, context, menus, wants_window, begin, page] = Choose(view, window, options);

    // 窗口自己
    const std::string head = "窗口 " + form_name;
    if (wants_window && begin == 0) {
        page.text = window.Line(self, head, view.data.comment, page.detail) + "\n";
        if (page.detail == Detail::kFull) {
            if (const std::string events = window.Available(self); !events.empty()) {
                page.text += "  " + events + "\n";
            }
        }
    } else {
        page.text = head + "（续）\n";
    }
    if (begin == 0) {
        AddMenus(page.text, view, api, options.components.empty() ? nullptr : &menus, page.detail);
    }

    // 组件
    std::vector<char> printed(nodes.size(), 0);
    std::map<int, int> current_tab;  // 选择夹节点 → 上一次写出的子夹
    for (std::size_t i = 0; i < nodes.size(); ++i) {
        if (!shown[i] && !context[i]) {
            continue;
        }
        const Node& node = nodes[i];
        const FormItem& item = *node.item;
        std::size_t indent = 2 * static_cast<std::size_t>(node.level);
        if (node.parent >= 0) {
            const FormItem& parent = *nodes[static_cast<std::size_t>(node.parent)].item;
            const project::ComponentType* type = window.Type(parent);
            // 每层选择夹多缩进一级给子夹行。
            for (int up = node.parent; up >= 0; up = nodes[static_cast<std::size_t>(up)].parent) {
                const project::ComponentType* above = window.Type(*nodes[static_cast<std::size_t>(up)].item);
                indent += above && above->tabs ? 2 : 0;
            }
            if (type && type->tabs && item.tab >= 0) {
                const auto last = current_tab.find(node.parent);
                if (last == current_tab.end() || last->second != item.tab) {
                    current_tab[node.parent] = item.tab;
                    const std::string title = window.TabTitle(parent, item.tab);
                    page.text += std::string(indent - 2, ' ') + "[子夹 " + std::to_string(item.tab + 1) +
                                 (title.empty() ? "" : " " + title) + "]\n";
                }
            }
        }
        const std::string name = window.TypeName(item) + " " + GbkToUtf8(item.name);
        page.text += std::string(indent, ' ');
        if (!shown[i]) {
            page.text += name + "（续）\n";
            continue;
        }
        page.text += window.Line(item, name, item.comment, page.detail);
        // 子组件因为层数限制没有列出时说明一下。
        int hidden = 0;
        for (std::size_t k = i + 1; k < nodes.size() && nodes[k].level > node.level; ++k) {
            hidden += nodes[k].parent == static_cast<int>(i) && !selected[k];
        }
        if (hidden) {
            page.text += " （含 " + std::to_string(hidden) + " 个子组件）";
        }
        page.text += "\n";
        if (page.detail == Detail::kFull) {
            if (const std::string events = window.Available(item); !events.empty()) {
                page.text += std::string(indent + 2, ' ') + events + "\n";
            }
        }
    }
    return page;
}

// ---------------------------------------------------------------- 解析

namespace {

[[noreturn]] void Fail(int line, const std::string& problem) {
    throw ToolError("text 第 " + std::to_string(line) + " 行：" + problem + "。什么都没有改");
}

// 一行里从左到右取内容。
struct Cursor {
    std::string_view rest;
    int line;

    void Spaces() {
        const std::size_t first = rest.find_first_not_of(' ');
        rest.remove_prefix(first == std::string_view::npos ? rest.size() : first);
    }
    std::string Word(std::string_view stop = " ") {
        const std::size_t end = std::min(rest.find_first_of(stop), rest.size());
        std::string word(rest.substr(0, end));
        rest.remove_prefix(end);
        return word;
    }
    std::string Quoted() {
        std::string text;
        for (std::size_t i = 1; i < rest.size(); ++i) {
            char c = rest[i];
            if (c == '"') {
                rest.remove_prefix(i + 1);
                return text;
            }
            if (c == '\\' && i + 1 < rest.size()) {
                c = rest[++i];
                c = c == 'n' ? '\n' : c == 'r' ? '\r' : c == 't' ? '\t' : c;
            }
            text += c;
        }
        Fail(line, "引号没有配对");
    }
    // 属性值。读不回去的（二进制数据、太长省略的）返回空。
    std::optional<forms::Value> Value() {
        if (rest.starts_with('"')) {
            return forms::Value(Quoted());
        }
        if (rest.starts_with('[')) {
            rest.remove_prefix(1);
            std::vector<std::string> list;
            while (true) {
                Spaces();
                if (rest.starts_with(']')) {
                    rest.remove_prefix(1);
                    return forms::Value(std::move(list));
                }
                if (rest.starts_with(',')) {
                    rest.remove_prefix(1);
                } else if (rest.starts_with('"')) {
                    list.push_back(Quoted());
                } else {
                    Fail(line, "列表要写成 [\"甲\", \"乙\"]");
                }
            }
        }
        if (rest.starts_with("（")) {
            const std::size_t end = rest.find("）");
            rest.remove_prefix(end == std::string_view::npos ? rest.size() : end + std::string_view("）").size());
            return std::nullopt;
        }
        const std::string word = Word();
        if (word == "真" || word == "假") {
            return forms::Value(word == "真");
        }
        const std::optional<double> number = project::ParseNumber(word);
        return number ? forms::Value(*number) : forms::Value(word);
    }
};

// 一行的缩进（空格数）和内容。
struct Line {
    int number;
    int indent;
    std::string_view text;
};

std::vector<Line> Split(std::string_view text) {
    std::vector<Line> lines;
    for (int number = 1; !text.empty(); ++number) {
        const std::size_t end = text.find('\n');
        std::string_view line = text.substr(0, end);
        text.remove_prefix(end == std::string_view::npos ? text.size() : end + 1);
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) {
            line.remove_suffix(1);
        }
        const std::size_t indent = line.find_first_not_of(' ');
        if (indent == std::string_view::npos) {
            continue;
        }
        if (line[indent] == '\t') {
            Fail(number, "缩进要用空格，每层两个");
        }
        lines.push_back({number, static_cast<int>(indent), line.substr(indent)});
    }
    return lines;
}

forms::Rect ParseRect(Cursor& cursor) {
    const std::string word = cursor.Word();
    int values[4];
    const char* at = word.data();
    const char* const end = word.data() + word.size();
    for (int i = 0; i < 4; ++i) {
        const auto [last, error] = std::from_chars(at, end, values[i]);
        if (error != std::errc() || (i < 3 ? last == end || *last != ',' : last != end)) {
            Fail(cursor.line, "名称后面要写 左边,顶边,宽度,高度，例如 16,24,80,32");
        }
        at = last + 1;
    }
    return {values[0], values[1], values[2], values[3]};
}

// 名称和位置后面的属性和事件。
void ParseRest(Cursor& cursor, const std::string& component, forms::Properties& properties,
               std::vector<std::string>& events, std::vector<std::string>& skipped) {
    while (true) {
        cursor.Spaces();
        if (cursor.rest.empty()) {
            return;
        }
        if (cursor.rest.starts_with("（续）") || cursor.rest.starts_with("（含 ")) {
            Fail(cursor.line, "这段文本是分批或限了层数读出来的，不完整。用完整的 read_form 结果");
        }
        if (cursor.rest.starts_with("（属性读不到）")) {
            skipped.push_back(component + " 的全部属性");
            return;
        }
        if (cursor.rest.starts_with("事件:")) {
            cursor.rest.remove_prefix(std::string_view("事件:").size());
            std::string list = cursor.Word();
            for (std::size_t at = 0; at < list.size();) {
                const std::size_t comma = std::min(list.find(',', at), list.size());
                events.push_back(list.substr(at, comma - at));
                at = comma + 1;
            }
            continue;
        }
        const std::string name = cursor.Word("= ");
        if (name.empty() || !cursor.rest.starts_with('=')) {
            Fail(cursor.line, "“" + name + "”应写成 属性=值，文本要加引号");
        }
        cursor.rest.remove_prefix(1);
        const bool nothing = cursor.rest.starts_with(Bytes(0));
        if (std::optional<forms::Value> value = cursor.Value()) {
            properties.emplace_back(name, std::move(*value));
        } else if (!nothing) {
            skipped.push_back(component + "." + name);
        }
    }
}

std::vector<forms::Menu> Menus(std::vector<Line> lines, std::vector<std::string>* events) {
    std::erase_if(lines, [](const Line& line) { return line.text.starts_with("可绑定:"); });
    std::vector<forms::Menu> menus;
    for (const Line& line : lines) {
        Cursor cursor{line.text, line.number};
        forms::Menu menu;
        const int step = line.indent - lines.front().indent;
        if (step < 0 || step % 2 || step / 2 > (menus.empty() ? 0 : menus.back().level + 1)) {
            Fail(line.number, "菜单用缩进表示层级，下一级多两个空格，不能跳级");
        }
        menu.level = step / 2;
        menu.name = cursor.Word();
        cursor.Spaces();
        if (!cursor.rest.starts_with('"')) {
            Fail(line.number, "菜单写成 名称 \"标题\" [快捷键=Ctrl+S] [可视=假] [禁止=真] [选中=真] [原名=旧名称]");
        }
        menu.title = cursor.Quoted();
        while (cursor.Spaces(), !cursor.rest.empty()) {
            if (cursor.rest.starts_with("事件:")) {
                cursor.Word();
                if (events) {
                    events->push_back(menu.name);
                }
                continue;
            }
            const std::string key = cursor.Word("= ");
            if (!cursor.rest.starts_with('=')) {
                Fail(line.number, "“" + key + "”应写成 属性=值");
            }
            cursor.rest.remove_prefix(1);
            const std::string value = cursor.rest.starts_with('"') ? cursor.Quoted() : cursor.Word();
            const auto flag = [&] {
                if (value != "真" && value != "假") {
                    Fail(line.number, key + " 只能写 真 或 假");
                }
                return value == "真";
            };
            if (key == "快捷键") {
                if (value.starts_with('#')) {
                    Fail(line.number, "这个快捷键没能换成文字写法，请改写成 Ctrl+S 这样");
                }
                menu.hot_key = value;
            } else if (key == "可视") {
                menu.visible = flag();
            } else if (key == "禁止") {
                menu.enabled = !flag();
            } else if (key == "选中") {
                menu.checked = flag();
            } else if (key == "原名") {
                menu.old_name = value;
            } else {
                Fail(line.number, "菜单没有属性“" + key + "”，只有 快捷键、可视、禁止、选中、原名");
            }
        }
        menus.push_back(std::move(menu));
    }
    return menus;
}

}  // namespace

std::vector<forms::Menu> ParseMenu(std::string_view text) {
    std::vector<Line> lines = Split(text);
    if (!lines.empty() && lines.front().text == "菜单") {
        lines.erase(lines.begin());
    }
    return Menus(std::move(lines), nullptr);
}

Parsed Parse(std::string_view text, const std::string& form) {
    Parsed parsed;
    const std::vector<Line> lines = Split(text);
    std::vector<std::pair<forms::Edit, int>> binds;  // 后面是行号
    const auto push = [&](forms::Edit edit, int number) {
        parsed.edits.push_back(std::move(edit));
        parsed.lines.push_back(number);
    };

    struct Open {
        int indent;
        std::string parent;  // 子组件放进哪里，空是窗口
        int tab;
    };
    std::vector<Open> open;
    const int base = lines.empty() ? 0 : lines.front().indent;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        const Line& line = lines[i];
        Cursor cursor{line.text, line.number};
        if (line.text.starts_with("可绑定:")) {
            continue;
        }
        if (line.text == "菜单") {
            std::vector<Line> menu_lines;
            while (i + 1 < lines.size() && lines[i + 1].indent > line.indent) {
                menu_lines.push_back(lines[++i]);
            }
            std::vector<std::string> selected;
            push(forms::SetMenus{Menus(std::move(menu_lines), &selected)}, line.number);
            for (std::string& name : selected) {
                binds.emplace_back(forms::BindEvent{std::move(name), "被选择"}, line.number);
            }
            continue;
        }
        while (!open.empty() && open.back().indent >= line.indent) {
            open.pop_back();
        }
        const std::string parent = open.empty() ? std::string() : open.back().parent;
        if (line.text.starts_with("[子夹 ")) {
            int tab = 0;
            const char* const at = line.text.data() + std::string_view("[子夹 ").size();
            if (std::from_chars(at, line.text.data() + line.text.size(), tab).ec != std::errc() || tab < 1 || parent.empty()) {
                Fail(line.number, "子夹行写成 [子夹 1]，放在选择夹下面，从 1 数起");
            }
            open.push_back({line.indent, parent, tab});
            continue;
        }
        const std::string type = cursor.Word();
        cursor.Spaces();
        std::string name = cursor.Word();
        const bool continued = name.ends_with("（续）");
        if (continued) {
            name.resize(name.size() - std::string_view("（续）").size());
        }
        std::vector<std::string> events;
        forms::Properties properties;
        if (type == "窗口" && line.indent == base && open.empty()) {
            cursor.Spaces();
            const forms::Rect rect = ParseRect(cursor);
            parsed.width = rect.width;
            parsed.height = rect.height;
            properties.emplace_back("左边", static_cast<double>(rect.left));
            properties.emplace_back("顶边", static_cast<double>(rect.top));
            ParseRest(cursor, form, properties, events, parsed.skipped);
            push(forms::SetProperties{form, std::move(properties), {}, {}}, line.number);
            for (std::string& event : events) {
                binds.emplace_back(forms::BindEvent{form, std::move(event)}, line.number);
            }
            continue;
        }
        if (continued) {
            Fail(line.number, "这段文本是分批读出来的，不完整。用完整的 read_form 结果");
        }
        if (name.empty()) {
            Fail(line.number, "组件行写成 类型 名称 左边,顶边,宽度,高度 [属性=值 …]");
        }
        cursor.Spaces();
        forms::AddComponent add;
        add.type = type;
        add.name = name;
        add.rect = ParseRect(cursor);
        add.parent = parent;
        add.tab = open.empty() ? 0 : open.back().tab;
        ParseRest(cursor, name, add.properties, events, parsed.skipped);
        push(std::move(add), line.number);
        for (std::string& event : events) {
            binds.emplace_back(forms::BindEvent{name, std::move(event)}, line.number);
        }
        open.push_back({line.indent, name, 0});
    }
    // 事件放最后绑：组件和菜单都建好了。
    for (auto& [bind, number] : binds) {
        push(std::move(bind), number);
    }
    return parsed;
}

}  // namespace form_text
