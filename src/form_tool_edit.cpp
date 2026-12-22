#include <algorithm>
#include <cmath>

#include "form_tool.h"

using nlohmann::json;

namespace form_edit {
namespace {

constexpr int kFarthest = 32767;

struct Operation {
    const char* name;
    const char* fields;  // 用空格隔开
    const char* example;
};

constexpr Operation kOperations[] = {
    {"set", "component properties rect copy_from copy", R"({"op":"set","component":"按钮1","properties":{"标题":"登录","左边":20}})"},
    {"add", "type name rect parent tab properties like", R"({"op":"add","type":"按钮","name":"登录按钮","rect":[16,24,80,32]})"},
    {"delete", "component", R"({"op":"delete","component":"标签1"})"},
    {"move", "component parent tab above to_top to_bottom", R"({"op":"move","component":"按钮1","parent":"分组框1"})"},
    {"rename", "component new_name", R"({"op":"rename","component":"按钮1","new_name":"登录按钮"})"},
    {"bind", "component event", R"({"op":"bind","component":"按钮1","event":"被单击"})"},
    {"unbind", "component event new_name", R"({"op":"unbind","component":"按钮1","event":"被单击","new_name":"旧的单击处理"})"},
    {"menu", "text", R"({"op":"menu","text":"文件菜单 \"文件(&F)\"\n  退出菜单 \"退出\""})"},
};

// 一个操作。出错时说明是第几个、哪个字段。
class Item {
public:
    Item(const json& edit, std::size_t index) : edit_(edit), number_(index + 1) {
        if (!edit.is_object() || !edit.contains("op") || !edit["op"].is_string()) {
            Fail("", std::string("每个操作是一个带 op 的对象，例如 ") + kOperations[0].example);
        }
        const std::string name = edit["op"];
        for (const Operation& operation : kOperations) {
            if (name == operation.name) {
                operation_ = &operation;
            }
        }
        if (!operation_) {
            std::string known;
            for (const Operation& operation : kOperations) {
                known += (known.empty() ? "" : "、") + std::string(operation.name);
            }
            Fail("op", "没有“" + name + "”，只有 " + known);
        }
        const std::string allowed = " " + std::string(operation_->fields) + " ";
        for (const auto& [key, value] : edit.items()) {
            if (key != "op" && (key.find(' ') != std::string::npos || allowed.find(" " + key + " ") == std::string::npos)) {
                Fail(key, "这个操作没有这个字段，它的写法是 " + std::string(operation_->example));
            }
        }
    }

    std::string op() const { return operation_->name; }
    bool has(const char* key) const { return edit_.contains(key); }
    const json& at(const char* key) const { return edit_.at(key); }

    [[noreturn]] void Fail(const std::string& field, const std::string& problem) const {
        std::string text = "第 " + std::to_string(number_) + " 个操作";
        if (operation_) {
            text += std::string("（") + operation_->name;
            if (const auto component = edit_.find(op() == std::string("add") ? "name" : "component");
                component != edit_.end() && component->is_string()) {
                text += " " + component->get<std::string>();
            }
            text += "）";
        }
        if (!field.empty()) {
            text += "的 " + field;
        }
        throw ToolError(text + "：" + problem + "。全部操作都没有执行");
    }

    std::string Text(const char* key, bool required) const {
        if (!has(key)) {
            if (required) {
                Fail(key, "缺少这个字段，写法是 " + std::string(operation_->example));
            }
            return {};
        }
        if (!at(key).is_string() || (required && at(key).get<std::string>().empty())) {
            Fail(key, "要写成非空的文本");
        }
        return at(key);
    }

    int Number(const json& value, const std::string& field, int minimum, int maximum) const {
        const double number = value.is_number() ? value.get<double>() : NAN;
        if (!(number >= minimum && number <= maximum) || number != std::floor(number)) {
            Fail(field, "要写 " + std::to_string(minimum) + " 到 " + std::to_string(maximum) + " 的整数（不加引号）");
        }
        return static_cast<int>(number);
    }

    bool Flag(const char* key) const {
        if (has(key) && !at(key).is_boolean()) {
            Fail(key, "要写 true 或 false");
        }
        return has(key) && at(key).get<bool>();
    }

    forms::Rect Rect() const {
        const json& rect = at("rect");
        if (!rect.is_array() || (rect.size() != 4 && rect.size() != 2)) {
            Fail("rect", "要写 [左边,顶边,宽度,高度]，例如 [16,24,80,32]；时钟这类功能组件可以只写 [左边,顶边]");
        }
        forms::Rect result;
        result.left = Number(rect[0], "rect[0]", -kFarthest, kFarthest);
        result.top = Number(rect[1], "rect[1]", -kFarthest, kFarthest);
        if (rect.size() == 4) {
            result.width = Number(rect[2], "rect[2]", 0, kFarthest);
            result.height = Number(rect[3], "rect[3]", 0, kFarthest);
        }
        return result;
    }

    forms::Value Value(const json& value, const std::string& field) const {
        if (value.is_boolean()) {
            return value.get<bool>();
        }
        if (value.is_number()) {
            return value.get<double>();
        }
        if (value.is_string()) {
            return value.get<std::string>();
        }
        if (value.is_array() && std::ranges::all_of(value, [](const json& each) { return each.is_string(); })) {
            return value.get<std::vector<std::string>>();
        }
        Fail(field, "值只能是 true/false、数值、文本或文本数组");
    }

    // 固定属性的类型在这里就能查出来，支持库的属性由底层按支持库的定义查。
    void CheckFixed(const std::string& name, const json& value) const {
        const std::string field = "properties." + name;
        if (name == "名称") {
            Fail(field, R"(改名要用单独的操作 {"op":"rename","component":旧名,"new_name":新名})");
        }
        if (name == "左边" || name == "顶边") {
            Number(value, field, -kFarthest, kFarthest);
        } else if (name == "宽度" || name == "高度" || name == "停留顺序") {
            Number(value, field, 0, kFarthest);
        } else if (name == "可视" || name == "禁止" || name == "可停留焦点" || name == "锁定") {
            if (!value.is_boolean() && value != "真" && value != "假") {
                Fail(field, "要写 true 或 false");
            }
        } else if ((name == "备注" || name == "标记") && !value.is_string()) {
            Fail(field, "要写文本");
        }
    }

    forms::Properties Properties() const {
        forms::Properties properties;
        if (!has("properties")) {
            return properties;
        }
        if (!at("properties").is_object()) {
            Fail("properties", R"(要写成对象，例如 {"标题":"登录","可视":false})");
        }
        for (const auto& [name, value] : at("properties").items()) {
            if (value.is_string() && value.get_ref<const std::string&>().starts_with("（")) {
                Fail("properties." + name,
                     "“（…字节）”只是读取结果里的占位，不能写回。图片等给文件完整路径，从别的组件照搬用 copy_from");
            }
            CheckFixed(name, value);
            properties.emplace_back(name, Value(value, "properties." + name));
        }
        return properties;
    }

    std::optional<int> Tab() const {
        return has("tab") ? std::optional(Number(at("tab"), "tab", 1, 255)) : std::nullopt;
    }

private:
    const json& edit_;
    const std::size_t number_;
    const Operation* operation_ = nullptr;
};

forms::Edit One(const Item& item) {
    const std::string op = item.op();
    if (op == "set") {
        forms::SetProperties set{item.Text("component", true), item.Properties(), item.Text("copy_from", false), {}};
        if (item.has("rect")) {
            if (!item.at("rect").is_array() || item.at("rect").size() != 4) {
                item.Fail("rect", "要写 [左边,顶边,宽度,高度]；只改一项时用 properties，例如 {\"左边\":20}");
            }
            const forms::Rect rect = item.Rect();
            for (const auto& [name, value] : {std::pair{"左边", rect.left}, {"顶边", rect.top}, {"宽度", rect.width}, {"高度", rect.height}}) {
                if (std::ranges::any_of(set.properties, [&](const auto& each) { return each.first == name; })) {
                    item.Fail("rect", std::string("和 properties.") + name + " 重复，只写一处");
                }
                set.properties.emplace_back(name, static_cast<double>(value));
            }
        }
        if (item.has("copy")) {
            const json& copy = item.at("copy");
            if (!copy.is_array() || !std::ranges::all_of(copy, [](const json& each) { return each.is_string(); })) {
                item.Fail("copy", R"(要写属性名称的数组，例如 ["字体","背景颜色"])");
            }
            if (set.copy_from.empty()) {
                item.Fail("copy", "要和 copy_from 一起用，copy_from 写从哪个组件复制");
            }
            set.copy = copy.get<std::vector<std::string>>();
        }
        if (set.properties.empty() && set.copy_from.empty()) {
            item.Fail("properties", "没有要改的内容");
        }
        return set;
    }
    if (op == "add") {
        forms::AddComponent add;
        add.like = item.Text("like", false);
        add.type = item.Text("type", add.like.empty());
        add.name = item.Text("name", false);
        if (!item.has("rect")) {
            item.Fail("rect", "缺少位置，写 [左边,顶边,宽度,高度]，相对于父组件");
        }
        add.rect = item.Rect();
        add.parent = item.Text("parent", false);
        add.tab = item.Tab().value_or(0);
        add.properties = item.Properties();
        return add;
    }
    if (op == "delete") {
        return forms::DeleteComponent{item.Text("component", true)};
    }
    if (op == "move") {
        forms::MoveComponent move;
        move.component = item.Text("component", true);
        if (item.has("parent")) {
            move.parent = item.Text("parent", false);
        }
        move.tab = item.Tab();
        move.above = item.Text("above", false);
        move.to_top = item.Flag("to_top");
        move.to_bottom = item.Flag("to_bottom");
        const int order = !move.above.empty() + move.to_top + move.to_bottom;
        if (order > 1) {
            item.Fail("above", "above、to_top、to_bottom 只能给一个");
        }
        if (!order && !move.parent && !move.tab) {
            item.Fail("", "要给 parent、tab、above、to_top、to_bottom 中的至少一个。只改位置用 set");
        }
        return move;
    }
    if (op == "rename") {
        return forms::Rename{item.Text("component", true), item.Text("new_name", true)};
    }
    if (op == "bind") {
        return forms::BindEvent{item.Text("component", true), item.Text("event", false)};
    }
    if (op == "unbind") {
        return forms::UnbindEvent{item.Text("component", true), item.Text("event", false), item.Text("new_name", false)};
    }
    if (!item.has("text")) {
        item.Fail("text", "缺少整个菜单的文本（空文本表示去掉菜单）");
    }
    try {
        return forms::SetMenus{form_text::ParseMenu(item.Text("text", false))};
    } catch (const ToolError& error) {
        item.Fail("text", error.what());
    }
}

}  // namespace

std::vector<forms::Edit> Parse(const json& edits) {
    if (!edits.is_array() || edits.empty()) {
        throw ToolError(std::string("edits 要是非空数组，例如 [") + kOperations[0].example + "]");
    }
    std::vector<forms::Edit> result;
    for (std::size_t i = 0; i < edits.size(); ++i) {
        result.push_back(One(Item(edits[i], i)));
    }
    return result;
}

}  // namespace form_edit
