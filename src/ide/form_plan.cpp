#include "ide/form_plan.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iterator>
#include <memory>
#include <optional>
#include <string_view>
#include <utility>

#include "ide/gbk.h"
#include "ide/rename.h"

#include <epl_sdk.h>

namespace project {

using form_format::Item;
using names::Fold;

namespace {

constexpr std::uint32_t kMenuPrefix = 0x26000000;
constexpr std::uint32_t kKindMask = 0xFF000000;
constexpr int kLargestSize = 32767;  // 和 IDE 的属性表一样
constexpr int kProviderSize = 32;    // 核心库的时钟这类组件，大小是固定的
constexpr std::size_t kMostItems = 5000;

// 可以写的自定义数据：核心支持库的这两种是文本的列表，其他的格式不公开。
constexpr const char* kItemList = "列表项目";
constexpr const char* kTabList = "子夹管理";
constexpr int kCoreLibrary = 1;
// lib2.h 只在注释里提到：数据源、数据提供者的名称，值是同一个窗口里组件的名称。
constexpr int kDataSourceName = 1018;
constexpr int kDataProviderName = 1019;

std::string Shown(std::string_view gbk) {
    return "“" + GbkToUtf8(gbk) + "”";
}

std::string ToGbkText(const std::string& utf8, const std::string& what) {
    std::string bad;
    const std::optional<std::string> gbk = Utf8ToGbk(utf8, bad);
    if (!gbk) {
        Refuse({what, "里的“", bad, "”不在 GBK 字符集里，易语言不能保存它"});
    }
    if (gbk->find('\0') != std::string::npos) {
        Refuse({what, "里不能有编码为 0 的字符"});
    }
    return *gbk;
}

struct Node {
    std::uint32_t id;
    Item item;
    std::string original;  // 原来的记录，新增的为空
    bool added = false;
    bool edited = false;
};

// like、copy_from 指的组件。
struct Source {
    const Node* node;     // 别的窗口的指向 other
    Node other;
    std::uint32_t form;   // 它所在的窗口
    std::string window;   // 别的窗口的名称，UTF-8；本窗口的为空
    bool foreign() const { return !window.empty(); }
};

int ReadInt(const forms::Value& value, const std::string& name, int low, int high) {
    PropertyValue result;
    bool is_file = false;
    PropertyInfo info{};
    info.type = UD_INT;
    if (const std::string problem = ParseValue(info, value, result, is_file); !problem.empty()) {
        Refuse({"“", name, "”", problem});
    }
    if (result.number < low || result.number > high) {
        Refuse({"“", name, "”要在 ", std::to_string(low), " 到 ", std::to_string(high), " 之间，不能是 ",
                std::to_string(result.number)});
    }
    return result.number;
}

bool ReadBool(const forms::Value& value, const std::string& name) {
    PropertyValue result;
    bool is_file = false;
    PropertyInfo info{};
    info.type = UD_BOOL;
    if (const std::string problem = ParseValue(info, value, result, is_file); !problem.empty()) {
        Refuse({"“", name, "”", problem});
    }
    return result.number != 0;
}

std::string ReadText(const forms::Value& value, const std::string& name) {
    const auto* const text = std::get_if<std::string>(&value);
    if (!text) {
        Refuse({"“", name, "”要给文本"});
    }
    return ToGbkText(*text, "“" + name + "”");
}

class Planner {
public:
    Planner(const PlanInput& input, const FormServices& services) : input_(input), services_(services), subs_(input.subs) {
        plan_.name = input.data.name;
        plan_.content.comment = input.data.comment;
        Load(input.data, false);
        for (const FormBinding& binding : input.data.bindings) {
            bindings_[{binding.component, binding.event}] = binding.sub_id;
        }
        committed_ = Snapshot();
    }

    void Resize(int width, int height) {
        Node& window = nodes_.front();
        window.item.width = width ? width : window.item.width;
        window.item.height = height ? height : window.item.height;
    }
    void CopyForm(const FormData& like);

    void Apply(const forms::Edit& edit) {
        std::visit([this](const auto& each) { Do(each); }, edit);
    }

    FormPlan Finish() {
        Flush();
        plan_.steps.insert(plan_.steps.end(), code_steps_.begin(), code_steps_.end());
        plan_.content = committed_;
        for (const Node& node : nodes_) {
            if (node.edited || node.added) {
                plan_.components.emplace_back(node.id == nodes_.front().id ? plan_.name : node.item.name, node.added);
            }
        }
        return std::move(plan_);
    }

private:
    void Do(const forms::SetProperties& edit);
    void Do(const forms::AddComponent& edit);
    void Do(const forms::DeleteComponent& edit);
    void Do(const forms::MoveComponent& edit);
    void Do(const forms::Rename& edit);
    void Do(const forms::BindEvent& edit);
    void Do(const forms::UnbindEvent& edit);
    void Do(const forms::SetMenus& edit);

    // ------------------------------------------------------------ 模型

    void Load(const FormData& data, bool as_new);

    FormContent Snapshot() const {
        FormContent content;
        content.comment = plan_.content.comment;
        for (const Node& node : nodes_) {
            content.ids.push_back(node.id);
            content.records.push_back(form_format::Build(node.item, node.original));
        }
        return content;
    }

    // 把模型里到现在为止的改动变成一个步骤。
    void Flush() {
        FormContent now = Snapshot();
        if (now != committed_) {
            committed_ = now;
            plan_.steps.push_back(ChangeContent{std::move(now)});
        }
    }

    Node* FindId(std::uint32_t id) {
        const auto node = std::ranges::find(nodes_, id, &Node::id);
        return node == nodes_.end() ? nullptr : &*node;
    }

    bool IsWindow(const Node& node) const { return &node == &nodes_.front(); }

    Node* FindName(const std::string& gbk) {
        const std::string name = Fold(gbk);
        if (name == Fold(plan_.name)) {
            return &nodes_.front();
        }
        const auto node = std::find_if(nodes_.begin() + 1, nodes_.end(),
                                       [&](const Node& each) { return Fold(each.item.name) == name; });
        return node == nodes_.end() ? nullptr : &*node;
    }

    Node& Find(const std::string& name) {
        std::string bad;
        const std::optional<std::string> gbk = Utf8ToGbk(name, bad);
        Node* const node = gbk && !gbk->empty() ? FindName(*gbk) : nullptr;
        if (!node) {
            throw PlanProblem(name.empty() ? "要写明是哪个组件" : "窗口" + Shown(plan_.name) + "里没有组件“" + name + "”");
        }
        Use(*node);
        return *node;
    }

    Node& FindComponent(const std::string& name) {
        Node& node = Find(name);
        if (node.item.is_menu()) {
            Refuse({"“", name, "”是菜单，改菜单要用整个菜单的写法"});
        }
        return node;
    }

    void Use(const Node& node) {
        if (node.id < kNewId) {
            plan_.used.insert(node.id);
        }
    }

    const ComponentClass& ClassOf(const Node& node) const {
        const auto found = std::ranges::find(input_.classes.classes, node.item.type, &ComponentClass::type);
        if (found == input_.classes.classes.end()) {
            Refuse({Shown(node.item.name), "所在的支持库没有载入，不能修改它"});
        }
        return *found;
    }

    const ComponentClass& FindClass(const std::string& name) const {
        std::vector<const ComponentClass*> found;
        for (const ComponentClass& each : input_.classes.classes) {
            const std::string short_name = GbkToUtf8(each.name);
            if (each.type != form_format::kWindowType && each.type != form_format::kMenuType &&
                (short_name == name || GbkToUtf8(each.library) + "." + short_name == name)) {
                found.push_back(&each);
            }
        }
        if (found.size() == 1) {
            return *found.front();
        }
        std::string all;
        if (found.empty()) {
            for (const ComponentClass& each : input_.classes.classes) {
                if (each.type != form_format::kWindowType && each.type != form_format::kMenuType && all.size() < 1500) {
                    all += (all.empty() ? "" : "、") + GbkToUtf8(each.name);
                }
            }
            throw PlanProblem("没有组件类型“" + name + "”。这个工程能用的有：" + all +
                              "。别的支持库的组件，要让用户先在 IDE 里勾选那个支持库");
        }
        for (const ComponentClass* each : found) {
            all += (all.empty() ? "“" : "、“") + GbkToUtf8(each->library) + "." + name + "”";
        }
        throw PlanProblem("有几个支持库都有组件类型“" + name + "”，请写成" + all + "之一");
    }

    void CheckNewName(const std::string& gbk, const Node* self) {
        if (gbk.empty()) {
            Refuse({"名称不能为空"});
        }
        if (gbk.size() > 255 || !services_.valid_name(gbk)) {
            Refuse({"名称", Shown(gbk), "不合法。要以汉字、字母或下划线开头，只能有汉字、字母、数字和下划线"});
        }
        const Node* const other = FindName(gbk);
        if (other && other != self) {
            Refuse({"这个窗口里已经有",
                    std::string(other->item.is_menu() ? "菜单" : IsWindow(*other) ? "窗口自己" : "组件"), "叫", Shown(gbk),
                    "，请换一个名称"});
        }
    }

    std::uint32_t NewId() { return next_id_++; }

    // 扩展界面的组件也带“功能组件”的标志，但大小是各自的。
    static bool HasFixedSize(const ComponentClass& type) { return type.invisible && HIWORD(type.type) == kCoreLibrary; }

    UnitData UnitOf(const Node& node) const {
        return {input_.data.id, node.id, node.item.type, node.item.width, node.item.height, node.item.data};
    }

    // 要改它自己的属性时用：支持库自己记子夹归属的，带上它的选择夹或者里面的组件，见 UnitData。
    // 归属只可能记在同一个支持库的组件里。里面的组件不论是哪个支持库的都带上，和设计器里一样，由选择夹自己决定记哪些。
    UnitData UnitInPlace(const Node& node) const {
        UnitData unit = UnitOf(node);
        const auto own_tabs = [&](const Node& each) {
            const auto type = std::ranges::find(input_.classes.classes, each.item.type, &ComponentClass::type);
            return type != input_.classes.classes.end() && OwnTabs(*type);
        };
        for (const Node& each : nodes_) {
            if (each.id == node.item.parent && HIWORD(each.item.type) == HIWORD(node.item.type) && own_tabs(each)) {
                unit.container.push_back(UnitOf(each));
            }
        }
        if (HasChildren(node.item) && own_tabs(node)) {
            for (auto each = nodes_.rbegin(); each != nodes_.rend(); ++each) {
                if (each->item.parent == node.id && !each->item.is_menu()) {
                    unit.inside.push_back(UnitOf(*each));
                }
            }
        }
        return unit;
    }

    // ------------------------------------------------------------ 层级

    // 选择夹的子组件表用 0 隔开各个子夹，末尾有没有 0 都可能，所以有几个子夹要问组件自己。
    int TabCount(const Node& tabs) const { return services_.count_tabs(UnitOf(tabs)); }

    // 第 tab 个子夹（从 0 数起）在子组件表里从哪里开始。前面的子夹是空的时可能还没有写 0，这时补上。
    static std::size_t TabBegin(std::vector<std::uint32_t>& children, int tab) {
        std::size_t at = 0;
        for (; tab > 0; --tab) {
            at = static_cast<std::size_t>(std::find(children.begin() + static_cast<std::ptrdiff_t>(at), children.end(), 0u) - children.begin());
            if (at == children.size()) {
                children.push_back(0);
            }
            ++at;
        }
        return at;
    }

    // 子夹的个数变了以后，让子组件表跟上。
    void SetTabCount(Node& node, int count) {
        std::vector<std::uint32_t>& children = node.item.children;
        if (count > 0) {
            TabBegin(children, count - 1);
        }
        std::size_t end = 0;
        for (int tab = 0; tab < count && end < children.size(); ++tab) {
            end = static_cast<std::size_t>(std::find(children.begin() + static_cast<std::ptrdiff_t>(end), children.end(), 0u) - children.begin()) + 1;
        }
        for (std::size_t i = end; i < children.size(); ++i) {
            if (children[i] != 0) {
                Refuse({"第 ", std::to_string(count), " 个以后的子夹里还有组件", Shown(FindId(children[i])->item.name),
                        "，要先移走或删掉它们才能减少子夹"});
            }
        }
        children.resize(std::min(end, children.size()));
    }

    void Attach(Node& node, Node* parent, int tab) {
        node.item.parent = parent ? parent->id : 0;
        if (!parent) {
            return;
        }
        std::size_t at = 0;
        if (ClassOf(*parent).tabs) {
            if (const int count = TabCount(*parent); tab >= count) {
                Refuse({Shown(parent->item.name), "只有 ", std::to_string(count), " 个子夹，没有第 ",
                        std::to_string(tab + 1), " 个"});
            }
            at = TabBegin(parent->item.children, tab);
        }
        parent->item.children.insert(parent->item.children.begin() + static_cast<std::ptrdiff_t>(at), node.id);
    }

    void Detach(Node& node) {
        if (Node* const parent = node.item.parent ? FindId(node.item.parent) : nullptr) {
            std::erase(parent->item.children, node.id);
        }
        node.item.parent = 0;
    }

    Node* FindParent(const std::string& name) {
        if (name.empty()) {
            return nullptr;
        }
        Node& parent = FindComponent(name);
        if (IsWindow(parent)) {
            return nullptr;
        }
        const ComponentClass& type = ClassOf(parent);
        if (OwnTabs(type)) {
            std::string note = Shown(parent.item.name) + "的子夹由支持库自己管理，工具不能指定放在哪个子夹，请让用户在 IDE 里确认位置";
            if (std::ranges::find(plan_.notes, note) == plan_.notes.end()) {
                plan_.notes.push_back(std::move(note));
            }
        }
        if (!type.container) {
            Refuse({"“", name, "”不是容器，里面不能放别的组件"});
        }
        return &parent;
    }

    // 1 起的子夹序号换成 0 起的，0 表示没有指定。
    int TabIndex(const Node* parent, int tab) const {
        if (tab < 0 || (tab > 0 && !(parent && ClassOf(*parent).tabs))) {
            throw PlanProblem(tab < 0 ? "子夹从 1 数起" : "父组件不是选择夹，不能指定子夹");
        }
        return std::max(tab, 1) - 1;
    }

    // 有的选择夹不用 IDE 的子组件表分子夹，由支持库自己在“子夹管理”里记着里面的组件各属于哪一个，我们看不到。
    // 是这样的就返回那项属性。
    static const PropertyInfo* OwnTabs(const ComponentClass& type) {
        const auto info = std::ranges::find_if(type.properties, [](const PropertyInfo& each) { return GbkToUtf8(each.name) == kTabList; });
        return type.tabs || info == type.properties.end() ? nullptr : &*info;
    }

    static bool HasChildren(const Item& item) {
        return std::ranges::any_of(item.children, [](std::uint32_t child) { return child != 0; });
    }

    // ------------------------------------------------------------ 属性

    void SetFixed(Node& node, const std::string& name, const forms::Value& value);
    void SetAll(Node& node, const forms::Properties& properties);
    std::unique_ptr<Source> FindSource(const std::string& name);
    // 别的窗口的数据里指向它自己内部的内容，不能原样带过来。wanted 为空表示整份复制。
    void CheckForeign(const Source& source, const std::string& shown, const Node& target,
                      const std::vector<std::string>& wanted);
    void CopyFrom(Node& node, const std::string& source, const std::vector<std::string>& wanted);
    const PropertyInfo& FindProperty(const Node& node, const std::string& name) const;
    bool Writable(const Node& node, const PropertyInfo& info) const {
        const std::string name = GbkToUtf8(info.name);
        return info.type != UD_CUSTOMIZE || (HIWORD(node.item.type) == kCoreLibrary && (name == kItemList || name == kTabList));
    }
    void ChangeData(Node& node, const std::vector<PropertyEdit>& edits, const std::vector<std::string>& names);

    // ------------------------------------------------------------ 事件

    std::string EventSubName(const Node& node, const std::string& event) const {
        return "_" + (IsWindow(node) ? plan_.name : node.item.name) + "_" + event;
    }
    // 事件的编号和名称。菜单只有一个事件，可以不写名称。
    std::pair<int, std::string> FindEvent(const Node& node, const std::string& name) const;
    SubInfo* FindSub(std::uint32_t id) {
        const auto sub = std::ranges::find(subs_, id, &SubInfo::id);
        return sub == subs_.end() ? nullptr : &*sub;
    }
    SubInfo* FindSub(const std::string& name) {
        const auto sub = std::ranges::find_if(subs_, [&](const SubInfo& each) { return Fold(each.name) == Fold(name); });
        return sub == subs_.end() ? nullptr : &*sub;
    }
    // 组件或菜单要删掉了。
    void KeepSubs(const Node& node) {
        std::erase_if(code_steps_, [&](const FormStep& step) {
            const auto* const add = std::get_if<AddEventSub>(&step);
            return add && add->component == node.id;
        });
        for (auto binding = bindings_.begin(); binding != bindings_.end();) {
            if (binding->first.first != node.id) {
                ++binding;
                continue;
            }
            if (binding->second >= kNewId) {  // 同一次调用里刚绑定的，还没有建
                std::erase_if(subs_, [&](const SubInfo& each) { return each.id == binding->second; });
            } else if (const SubInfo* const sub = FindSub(binding->second)) {
                plan_.kept_subs.push_back(sub->name);
            }
            binding = bindings_.erase(binding);
        }
    }
    void RenameNode(Node& node, const std::string& name);

    // 扩展界面的“窗口EX”铺满整个窗口。设计器开着时只能用最先创建的那个，去掉它或者后来再加，设计器显示的就不对了。
    // 新建窗口时可以带上它，因为撤销时整个窗口都会去掉。
    void RequireMovable(const Node& node, const char* what) const {
        if (!node.added && !IsWindow(node) && ClassOf(node).covers_window) {
            Refuse({Shown(ClassOf(node).name), "管着整个窗口，由工具", what,
                    "会损坏设计器，所以不能做，请让用户在 IDE 里改。它的属性可以改"});
        }
    }

    const PlanInput& input_;
    const FormServices& services_;
    std::map<std::string, FormData> others_;  // 复制时读过的别的窗口，一次计划里每个只读一遍
    std::vector<Node> nodes_;  // 第一个是窗口自己，先后和集合里的相同
    std::vector<SubInfo> subs_;
    std::map<std::pair<std::uint32_t, int>, std::uint32_t> bindings_;  // （组件，事件号）→ 子程序
    FormContent committed_;                 // 做完已经放进计划的步骤以后的样子
    std::vector<FormStep> code_steps_;      // 绑定和解绑放在最后做
    std::uint32_t next_id_ = kNewId;
    std::uint32_t next_sub_ = kNewId;
    FormPlan plan_;
};

void Planner::Load(const FormData& data, bool as_new) {
    std::map<std::uint32_t, std::uint32_t> ids = {{0, 0}};
    std::vector<Node> loaded;
    for (std::size_t i = 0; i < data.ids.size(); ++i) {
        Node node{data.ids[i], {}, form_format::WithoutLive(data.records[i]), as_new, false};
        // 能原样组装回去，才说明没有认不出的内容。
        if (!form_format::Parse(node.original, node.item) || form_format::Build(node.item, node.original) != node.original) {
            Refuse({"窗口里有认不出的数据，不能修改"});
        }
        if (as_new && i > 0) {
            node.id = NewId();
        }
        ids[data.ids[i]] = node.id;
        loaded.push_back(std::move(node));
    }
    if (loaded.empty() || loaded.front().item.type != form_format::kWindowType) {
        Refuse({"窗口的数据不完整，不能修改"});
    }
    for (Node& node : loaded) {
        node.item.parent = ids.at(node.item.parent);
        for (std::uint32_t& child : node.item.children) {
            child = ids.at(child);
        }
    }
    nodes_ = std::move(loaded);
}

void Planner::CopyForm(const FormData& like) {
    const std::uint32_t id = nodes_.front().id;
    Load(like, true);
    Node& window = nodes_.front();
    for (Node& node : nodes_) {
        node.item.parent = node.item.parent == window.id ? id : node.item.parent;
    }
    window.id = id;
    window.added = false;
    window.edited = true;
    plan_.content.comment = like.comment;
    for (const Node& node : nodes_) {
        const auto type = std::ranges::find(input_.classes.classes, node.item.type, &ComponentClass::type);
        if (type != input_.classes.classes.end() && OwnTabs(*type) && HasChildren(node.item)) {
            plan_.notes.push_back(Shown(node.item.name) + "里面的组件属于哪个子夹由支持库自己记着，照搬以后可能不一样，请让用户在 IDE 里确认");
        }
    }
}

// ---------------------------------------------------------------- 属性

void Planner::SetFixed(Node& node, const std::string& name, const forms::Value& value) {
    Item& item = node.item;
    const bool fixed_size = !IsWindow(node) && HasFixedSize(ClassOf(node));
    const auto state = [&](std::uint32_t flag) {
        item.state = ReadBool(value, name) ? item.state | flag : item.state & ~flag;
    };
    if (name == "左边" || name == "顶边") {
        (name == "左边" ? item.left : item.top) = ReadInt(value, name, -kLargestSize, kLargestSize);
    } else if (name == "宽度" || name == "高度") {
        const int size = ReadInt(value, name, 0, kLargestSize);
        int& now = name == "宽度" ? item.width : item.height;
        if (fixed_size && size != kProviderSize && size != now) {  // 老工程里有别的大小，照原样写回不算改
            Refuse({"“", name, "”不能改，功能组件的大小是固定的"});
        }
        now = size;
    } else if (name == "标记") {
        item.tag = ReadText(value, name);
    } else if (name == "备注") {
        (IsWindow(node) ? plan_.content.comment : item.comment) = ReadText(value, name);
    } else if (name == "可视") {
        state(form_format::kVisible);
    } else if (name == "禁止") {
        state(form_format::kDisabled);
    } else if (name == "可停留焦点" && !IsWindow(node)) {
        state(form_format::kTabStop);
    } else if (name == "锁定" && !IsWindow(node)) {
        state(form_format::kLocked);
    } else if (name == "停留顺序" && !IsWindow(node)) {
        item.tab_index = ReadInt(value, name, 0, kLargestSize);
    } else if (name == "鼠标指针") {
        const auto* const text = std::get_if<std::string>(&value);
        if (text && !text->empty() && *text != "默认") {
            item.cursor = services_.load(*text);
        } else {
            const int number = text ? 0 : ReadInt(value, name, -1, 100000);
            if (number != 0 || !item.cursor.empty()) {  // 空的也是默认，不用改成 0
                item.cursor.assign(reinterpret_cast<const char*>(&number), sizeof(number));
            }
        }
    } else {
        Refuse({"窗口没有“", name, "”属性"});
    }
}

const PropertyInfo& Planner::FindProperty(const Node& node, const std::string& name) const {
    const ComponentClass& type = ClassOf(node);
    const std::size_t at = name.rfind('@');
    const std::string plain = name.substr(0, at);
    std::vector<const PropertyInfo*> found;
    for (const PropertyInfo& info : type.properties) {
        if (GbkToUtf8(info.name) == plain && (at == std::string::npos || std::to_string(info.index) == name.substr(at + 1))) {
            found.push_back(&info);
        }
    }
    if (found.empty()) {
        std::string all;
        for (const PropertyInfo& info : type.properties) {
            if (!(info.state & (UW_ONLY_READ | UW_CANNOT_INIT | UW_IS_HIDED)) && all.size() < 600) {
                all += (all.empty() ? "" : "、") + GbkToUtf8(info.name);
            }
        }
        Refuse({Shown(type.name), "没有“", name, "”属性。它自己的属性有：", all});
    }
    if (found.size() > 1) {
        std::string all;
        for (const PropertyInfo* info : found) {
            all += (all.empty() ? "“" : "、“") + plain + "@" + std::to_string(info->index) + "”";
        }
        Refuse({"有几个属性都叫“", plain, "”，请写成", all, "之一"});
    }
    if (found.front()->state & (UW_ONLY_READ | UW_CANNOT_INIT)) {
        Refuse({"“", name, "”是只读的，或者只能在运行时设置"});
    }
    return *found.front();
}

void Planner::ChangeData(Node& node, const std::vector<PropertyEdit>& edits, const std::vector<std::string>& names) {
    const std::vector<PropertyInfo>& properties = ClassOf(node).properties;
    ChangedData changed;
    try {
        changed = services_.change(UnitInPlace(node), edits);
    } catch (const Error& error) {
        if (error.reason != Error::Reason::kUnsupported) {
            throw;
        }
        Refuse({error.what()});
    }
    if (changed.failed >= 0) {
        const auto failed = static_cast<std::size_t>(changed.failed);
        const PropertyInfo& info = properties[static_cast<std::size_t>(edits[failed].index)];
        Refuse({"支持库没有接受“", names[failed], "”的新值，得到的是 ", FormatProperty(info, changed.actual),
                "，可能超出了允许的范围"});
    }
    std::string linked;
    for (const int index : changed.linked) {
        const PropertyInfo& info = properties[static_cast<std::size_t>(index)];
        const std::string name = GbkToUtf8(info.name);
        // 数据写坏时，后面的字体、图片会跟着变，不能当成正常的联动。
        if (info.type == UD_FONT || info.type == UD_PIC || info.type == UD_ICON || info.type == UD_MUSIC || info.type == UD_IMAGE_LIST) {
            Refuse({"改“", names.front(), "”会连带改掉“", name, "”，可能会损坏它，不能这样改"});
        }
        linked += (linked.empty() ? "“" : "、“") + name + "”";
    }
    if (!linked.empty()) {
        plan_.notes.push_back(Shown(IsWindow(node) ? plan_.name : node.item.name) + "的" + linked + "由支持库自动跟着改了");
    }
    node.item.data = std::move(changed.data);
    if (ClassOf(node).tabs) {
        SetTabCount(node, TabCount(node));
    }
}

void Planner::SetAll(Node& node, const forms::Properties& properties) {
    std::vector<PropertyEdit> edits;
    std::vector<std::string> names;
    for (const auto& [name, value] : properties) {
        if (name == "名称") {
            Refuse({"改名称要用改名的操作，这样代码里的引用会一起改"});
        }
        if (std::ranges::find(forms::kFixedProperties, name) != std::end(forms::kFixedProperties)) {
            SetFixed(node, name, value);
            continue;
        }
        const PropertyInfo& info = FindProperty(node, name);
        if (!Writable(node, info)) {
            Refuse({"“", name, "”是支持库的自定义数据，格式不公开，不能直接写，原来的内容没有动。",
                    "想要同样的效果，可以用 copy_from 从同类组件复制，或者让用户在 IDE 里设置"});
        }
        PropertyEdit edit{info.index, {}};
        bool is_file = false;
        if (const std::string problem = ParseValue(info, value, edit.value, is_file); !problem.empty()) {
            Refuse({"“", name, "”", problem});
        }
        if (is_file) {
            edit.value.bytes = services_.load(edit.value.bytes);
        }
        std::erase_if(edits, [&](const PropertyEdit& each) { return each.index == edit.index; });
        edits.push_back(std::move(edit));
        names.push_back(name);
    }
    if (!edits.empty()) {
        ChangeData(node, edits, names);
    }
}

std::unique_ptr<Source> Planner::FindSource(const std::string& name) {
    auto result = std::make_unique<Source>();
    result->form = input_.data.id;
    // 组件和窗口的名称里不能有“.”。
    const std::size_t dot = name.find('.');
    if (dot == std::string::npos) {
        result->node = &FindComponent(name);
        return result;
    }
    const std::string window = name.substr(0, dot);
    const std::string component = name.substr(dot + 1);
    std::string bad;
    const std::optional<std::string> gbk_window = Utf8ToGbk(window, bad);
    const std::optional<std::string> gbk_component = Utf8ToGbk(component, bad);
    if (window.empty() || component.empty() || !gbk_window || !gbk_component) {
        Refuse({"“", name, "”要写成 组件名，或者 窗口名.组件名"});
    }
    if (Fold(*gbk_window) == Fold(plan_.name) || Fold(*gbk_window) == Fold(input_.data.name)) {
        result->node = &FindComponent(component);
        return result;
    }
    auto found = others_.find(Fold(*gbk_window));
    if (found == others_.end()) {
        std::optional<FormData> data = services_.other_form ? services_.other_form(window) : std::nullopt;
        if (!data) {
            Refuse({"没有窗口“", window, "”"});
        }
        found = others_.emplace(Fold(*gbk_window), std::move(*data)).first;
    }
    const FormData& data = found->second;
    for (std::size_t i = 0; i < data.ids.size(); ++i) {
        Item item;
        if (!form_format::Parse(data.records[i], item)) {
            Refuse({"窗口“", window, "”里有认不出的数据，不能从它复制"});
        }
        if (Fold(i ? item.name : data.name) != Fold(*gbk_component)) {
            continue;
        }
        if (item.is_menu()) {
            Refuse({"“", name, "”是菜单，改菜单要用整个菜单的写法"});
        }
        result->other = {data.ids[i], std::move(item), {}, false, false};
        result->node = &result->other;
        result->form = data.id;
        result->window = GbkToUtf8(data.name);
        return result;
    }
    Refuse({"窗口“", window, "”里没有组件“", component, "”"});
}

void Planner::CheckForeign(const Source& source, const std::string& shown, const Node& target,
                           const std::vector<std::string>& wanted) {
    if (!source.foreign()) {
        return;
    }
    const ComponentClass& type = ClassOf(target);
    const auto copied = [&](const PropertyInfo& info) {
        return wanted.empty() || std::ranges::any_of(wanted, [&](const std::string& name) {
                   return &FindProperty(target, name) == &info;
               });
    };
    std::vector<PropertyValue> values;
    for (const PropertyInfo& info : type.properties) {
        if ((info.type != kDataSourceName && info.type != kDataProviderName) || !copied(info)) {
            continue;
        }
        if (values.empty()) {
            values = services_.read({source.form, source.node->id, source.node->item.type, source.node->item.width,
                                     source.node->item.height, source.node->item.data});
        }
        const PropertyValue& value = values[static_cast<std::size_t>(info.index)];
        if (value.known && !value.bytes.empty() && !FindName(value.bytes)) {
            Refuse({"“", shown, "”的“", GbkToUtf8(info.name), "”指向", Shown(value.bytes), "，窗口", Shown(plan_.name),
                    "里没有它，照搬过来会指错。用 set 的 copy_from 加 copy，只写要复制的其他属性"});
        }
    }
}

void Planner::CopyFrom(Node& node, const std::string& source_name, const std::vector<std::string>& wanted) {
    const std::unique_ptr<Source> found = FindSource(source_name);
    const Node& source = *found->node;
    if (source.item.type != node.item.type) {
        Refuse({"“", source_name, "”和它不是同一种组件，不能复制属性"});
    }
    if (&source == &node) {
        Refuse({"不能从它自己复制"});
    }
    CheckForeign(*found, source_name, node, wanted);
    const ComponentClass& type = ClassOf(node);
    // 换掉子夹，里面的组件属于哪个子夹的记录就没了，它们会跑到别的子夹，或者留在已经没有的子夹里，再也看不见。
    // 来源里面有没有组件不要紧：支持库创建组件时，会去掉不是自己里面的那些。
    if (const PropertyInfo* const tabs = OwnTabs(type);
        tabs && HasChildren(node.item) &&
        (wanted.empty() || std::ranges::any_of(wanted, [&](const std::string& name) { return &FindProperty(node, name) == tabs; }))) {
        Refuse({Shown(node.item.name), "里面已经有组件，它们属于哪个子夹由支持库记在“", kTabList,
                "”里，换掉以后会跑到别的子夹或者看不见。只要外观就用 copy 写出要复制的属性，不带“", kTabList,
                "”；要改子夹，请让用户在 IDE 里改"});
    }
    // 放在支持库自己记子夹归属的选择夹里时，它自己的数据里也记着在哪个子夹，不能换成来源的，所以改成逐项复制。
    const bool each_property = wanted.empty() && !UnitInPlace(node).container.empty();
    if (wanted.empty() && !each_property) {
        node.item.data = source.item.data;
        if (type.tabs) {
            SetTabCount(node, TabCount(node));
        }
        return;
    }
    UnitData unit = UnitOf(source);
    unit.form = found->form;
    const std::vector<PropertyValue> values = services_.read(unit);
    std::vector<PropertyEdit> edits;
    if (each_property) {
        std::vector<std::string> names;
        for (const PropertyInfo& info : type.properties) {
            const PropertyValue& value = values[static_cast<std::size_t>(info.index)];
            if (value.known && !(info.state & (UW_ONLY_READ | UW_CANNOT_INIT))) {
                edits.push_back({info.index, value});
                names.push_back(GbkToUtf8(info.name));
            }
        }
        if (!edits.empty()) {
            ChangeData(node, edits, names);
        }
        return;
    }
    for (const std::string& name : wanted) {
        const PropertyInfo& info = FindProperty(node, name);
        if (type.tabs && GbkToUtf8(info.name) == kTabList && !Writable(node, info)) {
            Refuse({"“", name, "”不能单独复制，会损坏这个组件。可以照着它新建一个"});
        }
        const PropertyValue& value = values[static_cast<std::size_t>(info.index)];
        if (!value.known) {
            Refuse({"读不到“", source_name, "”的“", name, "”"});
        }
        edits.push_back({info.index, value});
    }
    ChangeData(node, edits, wanted);
}

void Planner::Do(const forms::SetProperties& edit) {
    Node& node = FindComponent(edit.component);
    if (edit.properties.empty() && edit.copy_from.empty()) {
        Refuse({"没有写要改哪些属性"});
    }
    if (!edit.copy_from.empty()) {
        CopyFrom(node, edit.copy_from, edit.copy);
    }
    SetAll(node, edit.properties);
    node.edited = true;
}

// ---------------------------------------------------------------- 增删和移动

void Planner::Do(const forms::AddComponent& edit) {
    if (nodes_.size() >= kMostItems) {
        Refuse({"窗口里的组件太多了"});
    }
    const std::unique_ptr<Source> source = edit.like.empty() ? nullptr : FindSource(edit.like);
    const Node* const like = source ? source->node : nullptr;
    if (like && like->item.type == form_format::kWindowType) {
        Refuse({"不能照着窗口自己新建组件"});
    }
    if (edit.type.empty() && !like) {
        Refuse({"要写明组件类型"});
    }
    const ComponentClass& type = edit.type.empty() ? ClassOf(*like) : FindClass(edit.type);
    if (like && like->item.type != type.type) {
        Refuse({"“", edit.like, "”不是", Shown(type.name), "，不能照着它新建"});
    }

    if (type.covers_window && !input_.is_new) {
        Refuse({Shown(type.name), "管着整个窗口，不能加到已有的窗口里，会损坏设计器。请让用户在 IDE 里加，",
                "或者新建一个带有它的窗口"});
    }

    Node node{NewId(), {}, {}, true, false};
    node.item.type = type.type;
    node.item.name = ToGbkText(edit.name, "名称");
    if (node.item.name.empty()) {
        for (int number = 1; node.item.name.empty() || FindName(node.item.name); ++number) {
            node.item.name = type.name + std::to_string(number);
        }
    }
    CheckNewName(node.item.name, nullptr);
    if (like) {
        const std::string name = node.item.name;
        if (source->foreign()) {
            Node empty = node;
            empty.item.type = type.type;
            CheckForeign(*source, edit.like, empty, {});
        }
        node.item = like->item;
        node.item.name = name;
        std::erase_if(node.item.children, [](std::uint32_t child) { return child != 0; });
    } else {
        // 和 IDE 在设计器里新建时一样。
        node.item.cursor.assign(4, '\0');
        node.item.state = type.invisible ? 0u : form_format::kVisible | (type.tab_stop ? form_format::kTabStop : 0u);
    }
    const auto size = [&](int wanted, int old, const char* name) {
        const int usual = old ? old : type.invisible ? kProviderSize : 0;
        const int result = HasFixedSize(type) ? kProviderSize : wanted ? wanted : usual;
        if (result <= 0 || result > kLargestSize) {
            Refuse({std::string("要写明"), name, "，在 1 到 32767 之间"});
        }
        return result;
    };
    const auto position = [](int value) {
        if (value < -kLargestSize || value > kLargestSize) {
            Refuse({"左边和顶边要在 -32767 到 32767 之间"});
        }
        return value;
    };
    node.item.left = position(edit.rect.left);
    node.item.top = position(edit.rect.top);
    node.item.width = size(edit.rect.width, like ? node.item.width : 0, "宽度");
    node.item.height = size(edit.rect.height, like ? node.item.height : 0, "高度");

    // IDE 把新组件放在最上层，也就是紧跟着窗口自己。
    const std::uint32_t id = node.id;
    nodes_.insert(nodes_.begin() + 1, std::move(node));
    SetAll(*FindId(id), edit.properties);
    Node* const parent = FindParent(edit.parent);
    if (parent && parent->id == id) {
        Refuse({"不能把组件放进它自己里面"});
    }
    Attach(*FindId(id), parent, TabIndex(parent, edit.tab));
}

void Planner::Do(const forms::DeleteComponent& edit) {
    Node& node = FindComponent(edit.component);
    if (IsWindow(node)) {
        Refuse({"这是窗口自己，删除窗口要用 delete_form"});
    }
    RequireMovable(node, "删除");
    Detach(node);
    std::vector<std::uint32_t> doomed = {node.id};
    for (std::size_t i = 0; i < doomed.size(); ++i) {
        const Node& each = *FindId(doomed[i]);
        RequireMovable(each, "删除");
        Use(each);
        KeepSubs(each);
        if (!each.added) {
            plan_.removed.push_back(each.item.name);
        }
        std::ranges::copy_if(each.item.children, std::back_inserter(doomed), [](std::uint32_t child) { return child != 0; });
    }
    std::erase_if(nodes_, [&](const Node& each) { return std::ranges::find(doomed, each.id) != doomed.end(); });
}

void Planner::Do(const forms::MoveComponent& edit) {
    Node* node = &FindComponent(edit.component);
    if (IsWindow(*node)) {
        Refuse({"窗口自己不能移动到别的组件里"});
    }
    RequireMovable(*node, "移动");
    const std::uint32_t id = node->id;
    const Node* const old_parent = node->item.parent ? FindId(node->item.parent) : nullptr;
    if (edit.parent || edit.tab) {
        Node* const parent = edit.parent ? FindParent(*edit.parent) : const_cast<Node*>(old_parent);
        for (const Node* up = parent; up; up = up->item.parent ? FindId(up->item.parent) : nullptr) {
            if (up->id == id) {
                Refuse({"不能把组件放进它自己或者它里面的组件"});
            }
        }
        const int tab = edit.tab ? *edit.tab
                        : parent == old_parent && parent && ClassOf(*parent).tabs
                            ? form_format::TabOf(parent->item, id) + 1
                            : 0;
        const int index = TabIndex(parent, tab);
        Detach(*node);
        Attach(*node, parent, index);
    }
    if (edit.to_top || edit.to_bottom || !edit.above.empty()) {
        const std::size_t target = [&]() -> std::size_t {
            if (edit.above.empty()) {
                return edit.to_top ? 0 : 1;
            }
            const Node& below = FindComponent(edit.above);
            const Node* const parent = node->item.parent ? FindId(node->item.parent) : nullptr;
            if (below.id == id || below.item.parent != node->item.parent || IsWindow(below) ||
                (parent && ClassOf(*parent).tabs &&
                 form_format::TabOf(parent->item, id) != form_format::TabOf(parent->item, below.id))) {
                Refuse({"“", edit.above, "”和它不在同一个容器里，不能比较上下"});
            }
            return below.id;
        }();
        const auto at = std::ranges::find(nodes_, id, &Node::id);
        Node moved = std::move(*at);
        nodes_.erase(at);
        const auto place = target == 0   ? nodes_.begin() + 1
                           : target == 1 ? nodes_.end()
                                         : std::ranges::find(nodes_, static_cast<std::uint32_t>(target), &Node::id);
        node = &*nodes_.insert(place, std::move(moved));
    }
    node->edited = true;
}

// ---------------------------------------------------------------- 名称和事件

void Planner::RenameNode(Node& node, const std::string& name) {
    const bool window = IsWindow(node);
    const std::string old = window ? plan_.name : node.item.name;
    if (old == name) {
        return;
    }
    if (!node.added) {
        // 新名称现在还被要删掉的组件占着，先把前面的改动做完。
        const bool occupied = std::ranges::any_of(committed_.ids, [&](std::uint32_t id) {
            Item item;
            form_format::Parse(committed_.records[static_cast<std::size_t>(std::ranges::find(committed_.ids, id) - committed_.ids.begin())], item);
            return id != node.id && Fold(item.name) == Fold(name);
        });
        if (occupied) {
            Flush();
        }
        plan_.steps.push_back(RenameItem{window ? 0 : node.id, old, name});
        if (!window) {
            const auto at = static_cast<std::size_t>(std::ranges::find(committed_.ids, node.id) - committed_.ids.begin());
            Item item;
            form_format::Parse(committed_.records[at], item);
            item.name = name;
            committed_.records[at] = form_format::Build(item, committed_.records[at]);
        }
    }
    // “_旧名_”开头的子程序一起改名。IDE 只看开头，会误改名称更长的组件的，所以要排除已经对应别的组件的。
    const std::string prefix = "_" + old + "_";
    for (SubInfo& sub : subs_) {
        const bool others = std::ranges::any_of(
            bindings_, [&](const auto& binding) { return binding.second == sub.id && binding.first.first != node.id; });
        if (others || !Fold(sub.name).starts_with(Fold(prefix))) {
            continue;
        }
        const std::string new_name = "_" + name + "_" + sub.name.substr(prefix.size());
        const SubInfo* const other = FindSub(new_name);
        if (other && other != &sub) {
            Refuse({"改名后事件子程序会叫", Shown(new_name), "，和已有的子程序重名，请换一个名称"});
        }
        sub.name = new_name;
        if (sub.id < kNewId) {
            plan_.steps.push_back(RenameSub{sub.id, new_name, true});
        }
    }
    for (FormStep& step : code_steps_) {
        if (auto* const add = std::get_if<AddEventSub>(&step); add && add->component == node.id) {
            add->name = "_" + name + "_" + add->name.substr(prefix.size());
        }
    }
    (window ? plan_.name : node.item.name) = name;
    node.edited = true;
}

void Planner::Do(const forms::Rename& edit) {
    Node& node = Find(edit.component);
    const std::string name = ToGbkText(edit.new_name, "名称");
    CheckNewName(name, &node);
    if (IsWindow(node) && input_.taken_names.contains(Fold(name))) {
        Refuse({"已经有窗口或程序集叫", Shown(name), "，请换一个名称"});
    }
    if (IsWindow(node) && GbkToUtf8(plan_.name) == "_启动窗口") {
        plan_.notes.push_back("易语言按名称“_启动窗口”找程序的启动窗口，改名以后要有“_启动子程序”或者另一个“_启动窗口”，否则不能编译");
    }
    RenameNode(node, name);
}

std::pair<int, std::string> Planner::FindEvent(const Node& node, const std::string& name) const {
    const ComponentClass& type = ClassOf(node);
    if (node.item.is_menu() && !type.events.empty() && (name.empty() || GbkToUtf8(type.events.front().name) == name)) {
        return {0, type.events.front().name};
    }
    std::string all;
    const auto search = [&](const std::vector<ComponentClass::Event>& events, int first, int step) -> std::optional<int> {
        for (std::size_t i = 0; i < events.size(); ++i) {
            const std::string each = GbkToUtf8(events[i].name);
            if (each == name) {
                return first + step * static_cast<int>(i);
            }
            all += events[i].hidden || each.empty() ? "" : (all.empty() ? "" : "、") + each;
        }
        return std::nullopt;
    };
    std::optional<int> found = search(type.events, 0, 1);
    if (!found && !type.invisible && !node.item.is_menu()) {
        found = search(input_.classes.common_events, -1, -1);
    }
    if (!found || name.empty()) {
        Refuse({Shown(type.name), "没有“", name, "”事件。它的事件有：", all});
    }
    std::string bad;
    return {*found, Utf8ToGbk(name, bad).value_or(std::string())};
}

void Planner::Do(const forms::BindEvent& edit) {
    Node& node = Find(edit.component);
    const auto [event, event_name] = FindEvent(node, edit.event);
    if (bindings_.contains({node.id, event})) {
        return;
    }
    const std::string name = EventSubName(node, event_name);
    if (FindSub(name)) {
        Refuse({"子程序", Shown(name),
                "已经存在，但参数或返回值类型和这个事件不同，所以没有对应上。请先改正它的参数，或者改名"});
    }
    subs_.push_back({next_sub_, name, true});
    bindings_[{node.id, event}] = next_sub_++;
    code_steps_.push_back(AddEventSub{node.id, event, name});
    node.edited = true;
}

void Planner::Do(const forms::UnbindEvent& edit) {
    Node& node = Find(edit.component);
    const auto [event, event_name] = FindEvent(node, edit.event);
    const auto binding = bindings_.find({node.id, event});
    if (binding == bindings_.end()) {
        Refuse({"“", edit.component, "”没有绑定“", GbkToUtf8(event_name), "”事件"});
    }
    SubInfo& sub = *FindSub(binding->second);
    if (sub.id >= kNewId) {
        Refuse({"这个事件是同一次调用里刚绑定的，去掉那一项就行"});
    }
    if (edit.new_name.empty()) {
        if (!sub.empty) {
            Refuse({"事件子程序", Shown(sub.name),
                    "里有代码。要保留代码就给出新名称；确实不要了，先用 edit_code_item 删掉它"});
        }
        code_steps_.push_back(DeleteSub{sub.id});
        std::erase_if(subs_, [&](const SubInfo& each) { return each.id == binding->second; });
    } else {
        const std::string name = ToGbkText(edit.new_name, "名称");
        if (name.size() > 255 || !services_.valid_name(name)) {
            Refuse({"名称", Shown(name), "不合法。要以汉字、字母或下划线开头，只能有汉字、字母、数字和下划线"});
        }
        if (FindSub(name)) {
            Refuse({"窗口程序集里已经有子程序", Shown(name), "，请换一个名称"});
        }
        sub.name = name;
        code_steps_.push_back(RenameSub{sub.id, name, false});
    }
    bindings_.erase(binding);
    node.edited = true;
}

// ---------------------------------------------------------------- 菜单

void Planner::Do(const forms::SetMenus& edit) {
    // 没有连在一起的菜单，IDE 的菜单编辑器也处理不了。
    const auto is_menu = [](const Node& node) { return node.item.is_menu(); };
    const auto first = std::ranges::find_if(nodes_, is_menu);
    const auto last = std::find_if_not(first, nodes_.end(), is_menu);
    if (std::find_if(last, nodes_.end(), is_menu) != nodes_.end()) {
        Refuse({"这个窗口的菜单数据不连续，不能修改，请让用户在 IDE 的菜单编辑器里改"});
    }
    const std::ptrdiff_t place = first == nodes_.end() ? 1 : first - nodes_.begin();
    for (auto node = first; node != last; ++node) {
        Use(*node);
    }

    // 先按旧名称认领编号，再改名，这样代码里的引用才会跟着变。
    std::vector<std::uint32_t> ids;
    std::set<std::string> new_names;
    int previous = -1;
    for (std::size_t i = 0; i < edit.menus.size(); ++i) {
        const forms::Menu& menu = edit.menus[i];
        const std::string where = "菜单第 " + std::to_string(i + 1) + " 项“" + menu.name + "”：";
        const std::string name = ToGbkText(menu.name, "菜单名称");
        const std::string old_name = menu.old_name.empty() ? name : ToGbkText(menu.old_name, "菜单名称");
        if (menu.level < 0 || menu.level > previous + 1) {
            Refuse({where, (i == 0 ? "第一项的层次要是 0" : "层次最多比上一项大 1")});
        }
        const bool has_child = i + 1 < edit.menus.size() && edit.menus[i + 1].level > menu.level;
        if (menu.level == 0 && !has_child) {
            Refuse({where, "顶层菜单下面至少要有一个子菜单，否则 IDE 不接受"});
        }
        previous = menu.level;
        if (name.empty() || name.size() > 255 || !services_.valid_name(name)) {
            Refuse({where, "名称不合法。每一项都要有名称，分隔条也要"});
        }
        if (!new_names.insert(Fold(name)).second) {
            Refuse({where, "名称重复了"});
        }
        const Node* const other = FindName(name);
        if (other && !other->item.is_menu()) {
            Refuse({where, "已经有组件或窗口叫这个名称"});
        }
        const Node* const old = FindName(old_name);
        const bool known = old && old->item.is_menu();
        if (!known && !menu.old_name.empty()) {
            Refuse({where, "没有原来叫“", menu.old_name, "”的菜单"});
        }
        if (known && std::ranges::find(ids, old->id) != ids.end()) {
            Refuse({where, "和前面的项指的是同一个旧菜单"});
        }
        ids.push_back(known ? old->id : NewId());
    }

    // 去掉不要的。
    for (const Node& node : nodes_) {
        if (node.item.is_menu() && std::ranges::find(ids, node.id) == ids.end()) {
            KeepSubs(node);
            plan_.removed.push_back(node.item.name);
        }
    }
    std::erase_if(nodes_, [&](const Node& node) { return node.item.is_menu() && std::ranges::find(ids, node.id) == ids.end(); });
    for (std::size_t i = 0; i < ids.size(); ++i) {
        Node* const node = FindId(ids[i]);
        const std::string name = ToGbkText(edit.menus[i].name, "菜单名称");
        if (node && node->item.name != name) {
            const Node* const other = FindName(name);
            if (other && other != node) {
                Refuse({"菜单", Shown(name), "的名称还被另一个菜单占着，互换名称要分两次改"});
            }
            RenameNode(*node, name);
        }
    }

    std::vector<Node> menus;
    for (std::size_t i = 0; i < ids.size(); ++i) {
        const forms::Menu& menu = edit.menus[i];
        const Node* const old = FindId(ids[i]);
        Node node = old ? *old : Node{ids[i], {}, {}, true, false};
        Item& item = node.item;
        const Item before = item;
        item.type = form_format::kMenuType;
        item.name = ToGbkText(menu.name, "菜单名称");
        item.title = ToGbkText(menu.title, "菜单标题");
        item.level = menu.level;
        item.state = (menu.visible ? 0u : form_format::kMenuHidden) | (menu.enabled ? 0u : form_format::kMenuDisabled) |
                     (menu.checked ? form_format::kMenuChecked : 0u);
        const std::vector<std::string>& keys = input_.classes.hot_keys;
        item.hot_key = 0;
        if (!menu.hot_key.empty()) {
            const auto same = [&](const std::string& key) { return Fold(GbkToUtf8(key)) == Fold(menu.hot_key); };
            const auto key = std::ranges::find_if(keys, same);
            if (key == keys.end()) {
                Refuse({"菜单“", menu.name, "”的快捷键“", menu.hot_key,
                        "”不能用，要写成“Ctrl+S”“F5”这样，并且在 IDE 菜单编辑器的列表里"});
            }
            item.hot_key = static_cast<std::uint32_t>(key - keys.begin());
        }
        node.edited = node.edited || item.hot_key != before.hot_key || item.level != before.level || item.state != before.state ||
                      item.title != before.title;
        menus.push_back(std::move(node));
    }
    std::erase_if(nodes_, is_menu);
    nodes_.insert(nodes_.begin() + place, std::make_move_iterator(menus.begin()), std::make_move_iterator(menus.end()));

    for (std::size_t i = 0; i < edit.menus.size(); ++i) {
        const forms::Menu& menu = edit.menus[i];
        // 读出来的原样写回时，已经绑定的什么都不做，不管它现在还点不点得到。
        if (!menu.selected || bindings_.contains({ids[i], 0})) {
            continue;
        }
        const bool has_child = i + 1 < edit.menus.size() && edit.menus[i + 1].level > menu.level;
        if (menu.title == "-" || has_child) {
            Refuse({"菜单第 ", std::to_string(i + 1), " 项“", menu.name, "”：",
                    has_child ? "有子菜单的项点了只是展开" : "分隔条点不到", "，绑了事件也不会触发，去掉“事件:被选择”"});
        }
        Do(forms::BindEvent{menu.name, "被选择"});
    }
}

}  // namespace

void Refuse(std::initializer_list<std::string_view> parts) {
    std::string text;
    for (const std::string_view part : parts) {
        text += part;
    }
    throw PlanProblem(text);
}

FormContent ContentOf(const FormData& data) {
    FormContent content{data.comment, data.ids, {}};
    for (const std::string& record : data.records) {
        content.records.push_back(form_format::WithoutLive(record));
    }
    return content;
}

FormPlan PlanForm(const PlanInput& input, const std::vector<forms::Edit>& edits, const FormServices& services) {
    Planner planner(input, services);
    if (input.like) {
        planner.CopyForm(*input.like);
    }
    planner.Resize(input.width, input.height);
    for (std::size_t i = 0; i < edits.size(); ++i) {
        try {
            planner.Apply(edits[i]);
        } catch (const PlanProblem& problem) {
            Refuse({"第 ", std::to_string(i + 1), " 项：", problem.what(), "。所有项都没有修改"});
        }
    }
    return planner.Finish();
}

}  // namespace project
