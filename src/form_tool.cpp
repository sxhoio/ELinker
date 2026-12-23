#include "form_tool.h"

#include <algorithm>
#include <charconv>

#include "ide/gbk.h"
#include "tool_support.h"

using nlohmann::json;

namespace {

constexpr int kMaxEdits = 500;
constexpr std::size_t kMaxChangedLines = 40;  // 结果里最多列几个改过的组件的内容

void AddList(json& result, const char* key, const std::vector<std::string>& list) {
    if (!list.empty()) {
        result[key] = list;
    }
}

// 执行 work。窗口的冲突里没有正文，单独说明。
template <class Work>
json Guarded(Work work) {
    try {
        return work();
    } catch (const Workspace::Conflict& conflict) {
        throw ToolError(Sentence(conflict.what()) + "工程没有改动。请用 read_form 读最新的内容后重试",
                        json{{"error", Sentence(conflict.what())}, {"form_hash", conflict.latest.hash}});
    } catch (const Workspace::Problem& problem) {
        throw ToolError(Sentence(problem.what()));
    }
}

// 只读这一次要写出来的组件的属性。
forms::View ReadShown(const FormApi& api, const std::string& form, const form_text::Options& options) {
    return api.read(form, [&](const forms::View& view) { return form_text::Needed(view, options); });
}

json ReadForm(const FormApi& api, const json& arguments) {
    form_text::Options options;
    options.components = arguments.value("components", std::vector<std::string>());
    options.depth = arguments.value("depth", 0);
    options.offset = arguments.value("offset", 0);
    options.limit = arguments.value("limit", options.limit);
    if (const std::string detail = arguments.value("detail", ""); !detail.empty()) {
        options.detail = detail == "outline" ? form_text::Detail::kOutline
                         : detail == "full"  ? form_text::Detail::kFull
                                             : form_text::Detail::kNormal;
    }
    const forms::View view = ReadShown(api, arguments.at("form"), options);
    const form_text::Page page = form_text::Render(view, options, api);
    json result = {{"text", page.text},
                   {"form_hash", view.hash},
                   {"total", page.total},
                   {"detail", page.detail == form_text::Detail::kOutline ? "outline"
                              : page.detail == form_text::Detail::kFull  ? "full"
                                                                         : "normal"}};
    if (!view.data.assembly.empty()) {
        result["assembly"] = GbkToUtf8(view.data.assembly);
    }
    if (page.next_offset) {
        result["next_offset"] = *page.next_offset;
    }
    if (page.detail == form_text::Detail::kOutline && !arguments.contains("detail")) {
        result["note"] = "组件多，这是概要。要看属性和事件参数，用 components 指名，或 detail 填 normal";
    }
    return result;
}

json WrittenJson(const forms::Written& written) {
    json result = {{"form", written.form}};
    if (!written.hash.empty()) {
        result["form_hash"] = written.hash;
    }
    if (!written.assembly.empty()) {
        result["assembly"] = written.assembly;
    }
    AddList(result, "removed", written.removed);
    AddList(result, "new_subs", written.new_subs);
    AddList(result, "kept_subs", written.kept_subs);
    if (!written.renamed.empty()) {
        json renamed = json::array();
        for (const forms::RenamedName& each : written.renamed) {
            json one = {{"from", each.from}, {"to", each.to}, {"references", each.references}};
            if (each.is_sub) {
                one["sub"] = true;
            }
            renamed.push_back(std::move(one));
        }
        result["renamed"] = std::move(renamed);
    }
    AddList(result, "notes", written.notes);
    if (!written.backup.empty()) {
        result["backup"] = written.backup;
    }
    return result;
}

// 改过和新增的组件现在的内容。已经写成功了，读不出来不能算失败。
void AddChanged(const FormApi& api, const forms::Written& written, json& result) {
    std::vector<std::string> names;
    for (const forms::EditedComponent& component : written.components) {
        if (names.size() < kMaxChangedLines) {
            names.push_back(component.name);
        }
    }
    if (names.empty()) {
        return;
    }
    try {
        form_text::Options options;
        options.components = names;
        options.detail = form_text::Detail::kNormal;
        result["changed"] = form_text::Render(ReadShown(api, written.form, options), options, api).text;
    } catch (const std::exception&) {
        result["changed_names"] = names;
    }
    if (written.components.size() > names.size()) {
        result["changed_total"] = written.components.size();
    }
}

json EditForm(const FormApi& api, const json& arguments) {
    const bool dry_run = arguments.value("dry_run", false);
    const std::vector<forms::Edit> edits = form_edit::Parse(arguments.at("edits"));
    const forms::Written written = api.edit(arguments.at("form"), arguments.at("form_hash"), edits, dry_run);
    json result = WrittenJson(written);
    if (dry_run) {
        result["dry_run"] = true;
        std::vector<std::string> names;
        for (const forms::EditedComponent& component : written.components) {
            names.push_back(component.name);
        }
        AddList(result, "changed_names", names);
    } else {
        AddChanged(api, written, result);
    }
    return result;
}

// 底层说的“第几项”是解析 text 得到的操作，换成行号，AI 才找得到。
std::string AtLine(const std::string& message, const std::vector<int>& lines) {
    constexpr std::string_view kBefore = "第 ", kAfter = " 项";
    const char* const end = message.data() + message.size();
    std::size_t number = 0;
    if (!message.starts_with(kBefore)) {
        return message;
    }
    const char* const rest = std::from_chars(message.data() + kBefore.size(), end, number).ptr;
    if (number < 1 || number > lines.size() || !std::string_view(rest, end).starts_with(kAfter)) {
        return message;
    }
    return "text 第 " + std::to_string(lines[number - 1]) + " 行" + std::string(rest + kAfter.size(), end);
}

json AddForm(const FormApi& api, const json& arguments) {
    forms::NewForm form;
    form.name = arguments.at("name");
    form.like = arguments.value("like", "");
    std::vector<int> lines;
    std::vector<std::string> skipped;
    if (const std::string text = arguments.value("text", ""); !text.empty()) {
        form_text::Parsed parsed = form_text::Parse(text, form.name);
        form.width = parsed.width;
        form.height = parsed.height;
        form.edits = std::move(parsed.edits);
        lines = std::move(parsed.lines);
        skipped = std::move(parsed.skipped);
    }
    json result;
    try {
        result = WrittenJson(api.add(form));
    } catch (const Workspace::Problem& problem) {
        throw Workspace::Problem(AtLine(problem.what(), lines));
    }
    if (!skipped.empty()) {
        result["skipped"] = skipped;  // 图片等写不进文本的内容，没有照搬
    }
    return result;
}

json DeleteForm(const FormApi& api, const json& arguments) {
    json result = WrittenJson(api.remove(arguments.at("form"), arguments.at("form_hash")));
    result["deleted"] = true;
    return result;
}

constexpr char kReadDescription[] =
    "读窗口界面（不用打开设计器）。text 里每个组件一行：类型 名称 左边,顶边,宽度,高度 属性=值 事件:已绑定的事件。"
    "缩进表示层级，选择夹的子组件在“[子夹 N]”下面（从 1 数起），写在后面的盖住前面的，只写和默认值不同的属性。例：\n"
    "窗口 启动窗口 50,50,400,300 标题=\"示例\" 事件:创建完毕\n"
    "  分组框 分组框1 16,16,200,88\n"
    "    按钮 按钮1 16,24,80,32 标题=\"确定\" 禁止=真 事件:被单击\n"
    "组件很多时默认只给概要（detail=outline）并分批（next_offset）。total 只算组件，不含窗口和菜单。"
    "用 components 指名可以看某几个组件的全部属性和能绑定的事件，菜单也行。事件子程序叫 _组件名_事件名，在 assembly 这个程序集里。";

constexpr char kEditDescription[] =
    "修改窗口。edits 按顺序执行，全部成功或全部不改，是一步撤销；不会自动保存工程。form_hash 用 read_form 返回的。"
    "属性名和值的写法同 read_form（布尔也可写 true/false）。各种操作：\n"
    "{\"op\":\"set\",\"component\":\"按钮1\",\"properties\":{\"标题\":\"登录\",\"左边\":20,\"字体\":\"宋体, 10, 粗体\"}}  "
    "可加 rect:[左,顶,宽,高]；copy_from:\"同类组件\" 或 \"窗口名.组件名\" 加 copy:[属性名] 照搬外观\n"
    "{\"op\":\"add\",\"type\":\"编辑框\",\"name\":\"账号框\",\"rect\":[16,24,120,24],\"parent\":\"分组框1\"}  "
    "可加 tab(选择夹第几个子夹)、properties、like(写法同 copy_from)\n"
    "{\"op\":\"delete\",\"component\":\"标签1\"}  子组件一起删，事件子程序保留（kept_subs）\n"
    "{\"op\":\"move\",\"component\":\"按钮1\",\"parent\":\"选择夹1\",\"tab\":2}  parent 为 \"\" 是窗口；"
    "叠放次序用 above:\"组件\"、to_top、to_bottom；改坐标用 set\n"
    "{\"op\":\"rename\",\"component\":\"按钮1\",\"new_name\":\"登录按钮\"}  代码里的引用和事件子程序一起改\n"
    "{\"op\":\"bind\",\"component\":\"登录按钮\",\"event\":\"被单击\"}  新建空的事件子程序，再用 edit_code_item 写内容\n"
    "{\"op\":\"unbind\",\"component\":\"按钮1\",\"event\":\"被单击\",\"new_name\":\"改成的子程序名\"}  不给 new_name 只删空子程序\n"
    "{\"op\":\"menu\",\"text\":\"文件菜单 \\\"文件(&F)\\\"\\n  退出菜单 \\\"退出\\\" 快捷键=Ctrl+Q\"}  整个菜单一次换掉，缩进两格是下一级，"
    "改菜单名写 原名=旧名称；项末尾写 事件:被选择 会建事件子程序\n"
    "component 写窗口名表示窗口自己。第三方组件的自定义数据（皮肤等，读到的是“（N字节）”）不能直接写，用 copy_from；"
    "有些选择夹的子夹不能改。图片属性给文件完整路径。";

constexpr char kAddDescription[] =
    "新建窗口。text 用 read_form 的格式（菜单、组件、层级、属性、事件都照做，事件会建成空子程序），例如密码框写成\n"
    "  编辑框 密码框 88,68,190,24 输入方式=密码输入\n"
    "或用 like 照着已有窗口复制界面（不复制代码）。都不给就是空窗口。不会自动保存工程。";

constexpr char kDeleteDescription[] =
    "删除窗口。和在 IDE 里删除一样，窗口程序集和里面的代码保留下来，变成普通程序集。"
    "form_hash 用 read_form 返回的。能撤销，不自动保存工程。";

}  // namespace

std::vector<Tool> MakeFormTools(FormApi api) {
    using namespace schema;
    const auto form = Text("窗口名称");
    const auto hash = Text("read_form 返回的 form_hash");
    // edits 里的字段随 op 不同，由工具自己核对，才能说清第几个操作错在哪里。
    const json edit = {{"type", "object"}};
    return {
        {"read_form", "读取窗口",
         kReadDescription,
         [api](int, const json& arguments) { return Guarded([&] { return ReadForm(api, arguments); }); },
         Object({{"form", form},
                 {"components", List(Text("组件、菜单或窗口的名称"), 1, 100, "只看这几个，默认给全部属性")},
                 {"depth", Integer(1, 32, "看几层；有 components 时是它们下面几层")},
                 {"detail", Choice({"outline", "normal", "full"}, "概要、非默认属性、全部属性")},
                 {"offset", Integer(0, 100000, "分批：从第几个组件开始")},
                 {"limit", Integer(1, 1000, "每批几个组件，默认 200")}},
                {"form"})},
        {"edit_form", "修改窗口", kEditDescription,
         [api](int, const json& arguments) { return Guarded([&] { return EditForm(api, arguments); }); },
         Object({{"form", form},
                 {"form_hash", hash},
                 {"edits", List(edit, 1, kMaxEdits, "操作列表，见工具说明")},
                 {"dry_run", Flag("只核对，不修改")}},
                {"form", "form_hash", "edits"}),
         false},
        {"add_form", "新建窗口", kAddDescription,
         [api](int, const json& arguments) { return Guarded([&] { return AddForm(api, arguments); }); },
         Object({{"name", Text("新窗口的名称")}, {"like", Text("照着哪个窗口新建")}, {"text", Text("read_form 格式的界面")}},
                {"name"}),
         false},
        {"delete_form", "删除窗口", kDeleteDescription,
         [api](int, const json& arguments) { return Guarded([&] { return DeleteForm(api, arguments); }); },
         Object({{"form", form}, {"form_hash", hash}}, {"form", "form_hash"}), false, true},
    };
}
