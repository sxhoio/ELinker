// search_commands 的结果整理和参数核对。用手写的数据，不需要 IDE。
#include <windows.h>

#include <epl_sdk.h>

#include <algorithm>

#include "arguments.h"
#include "check.h"
#include "command_tool.h"

using commands::Command;
using nlohmann::json;
using Kind = Command::Kind;

namespace {

Command Make(Kind kind, std::string name, std::string library = "系统核心支持库", std::string explain = "") {
    Command command;
    command.kind = kind;
    command.name = std::move(name);
    command.library = std::move(library);
    command.explain = std::move(explain);
    return command;
}

Command Left() {
    Command command = Make(Kind::kCommand, "取文本左边", "系统核心支持库",
                           "返回一个文本，其中包含指定文本中从左边算起的指定数量的字符。");
    command.arguments = {{"欲取其部分的文本", "文本型", "", ""}, {"欲取出字符的数目", "整数型", "超过长度时返回全部。", ""}};
    command.return_type = "文本型";
    return command;
}

// 打印出来方便看实际样子，返回第 index 条。
json Show(const commands::Result& result, const commands::Query& query = {"取"}) {
    const json content = CommandResultJson(query, result);
    std::printf("%s\n", content.dump(2).c_str());
    return content;
}

std::string At(const json& content, std::size_t index = 0) {
    return content.at("results").at(index).get<std::string>();
}

bool Has(const std::string& text, const char* part) {
    return text.find(part) != std::string::npos;
}

void TestSingleAndTwo() {
    const json one = Show({{Left()}, 1});
    CHECK(At(one) ==
          "取文本左边 (文本型 欲取其部分的文本, 整数型 欲取出字符的数目) → 文本型｜系统核心支持库\n"
          "返回一个文本，其中包含指定文本中从左边算起的指定数量的字符。\n"
          "  欲取出字符的数目：超过长度时返回全部。");
    CHECK(!one.contains("total") && !one.contains("hint") && !one.contains("project_path"));
    const json two = Show({{Left(), Left()}, 2});
    CHECK(two["results"].size() == 2 && Has(At(two, 1), "超过长度时返回全部"));
}

void TestMarks() {
    Command command = Make(Kind::kCommand, "寻找文本");
    command.arguments = {{"被搜寻的文本", "文本型", "", ""},
                         {"起始位置", "整数型", "", "", true},
                         {"结果", "整数型", "", "", false, true},
                         {"数组", "文本型", "", "", false, true, true},
                         {"区分", "逻辑型", "", "假", true}};
    command.return_type = "整数型[]";
    command.repeat_last = true;
    CHECK(At(Show({{command}, 1})) ==
          "寻找文本 (文本型 被搜寻的文本, [整数型 起始位置], 变量 整数型 结果, 变量 文本型[] 数组, [逻辑型 区分=假], …)"
          " → 整数型[]｜系统核心支持库");
    CHECK(At(Show({{Make(Kind::kCommand, "结束")}, 1})) == "结束 ()｜系统核心支持库");
}

void TestKinds() {
    Command method = Make(Kind::kMethod, "时钟.取标记值", "扩展界面支持库一", "取回标记。");
    method.return_type = "文本型";
    CHECK(At(Show({{method}, 1})) == "时钟.取标记值 () → 文本型｜扩展界面支持库一\n取回标记。");

    Command type = Make(Kind::kDataType, "时钟", "系统核心支持库", "按周期产生事件。");
    type.members = {{"左边", "整数型"}, {"标记", "文本型"}};
    type.properties = {"时钟周期"};
    type.methods = {"移动", "销毁"};
    type.events = {"周期事件"};
    CHECK(At(Show({{type}, 1})) ==
          "数据类型 时钟｜系统核心支持库\n按周期产生事件。\n成员：整数型 左边、文本型 标记\n"
          "属性：时钟周期\n方法：移动、销毁\n事件：周期事件");

    Command choice = Make(Kind::kDataType, "对齐方式");
    choice.members = {{"左对齐", "0"}, {"无", "-1"}};
    CHECK(Has(At(Show({{choice}, 1})), "\n取值：左对齐=0、无=-1"));

    Command constant = Make(Kind::kConstant, "#换行符");
    constant.value = "“\r\n”";
    CHECK(At(Show({{constant}, 1})) == "#换行符 = “ ”｜系统核心支持库");
    CHECK(At(Show({{Make(Kind::kConstant, "#空")}, 1})) == "#空｜系统核心支持库");

    Command sub = Make(Kind::kModuleSub, "子文本替换_高效", "模块", "批量替换。");
    sub.arguments = {{"源文本", "文本型", "要处理的文本", "", false, true}};
    sub.return_type = "文本型";
    CHECK(At(Show({{sub}, 1})) ==
          "子文本替换_高效 (变量 文本型 源文本) → 文本型｜模块\n批量替换。\n  源文本：要处理的文本");
    Command module_method = Make(Kind::kModuleMethod, "类_网页.访问", "模块");
    CHECK(At(Show({{module_method}, 1})) == "类_网页.访问 ()｜模块");
}

void TestMiss() {
    const json none = Show({});
    CHECK(none["results"].empty() && !none.contains("total"));
    CHECK(Has(none["hint"], "勾选") && Has(none["hint"], "模块没有引用") && Has(none["hint"], "不要自己编"));
    CHECK(!Has(none["hint"], "library"));
    CHECK(Has(Show({}, {"取", "网络"})["hint"], "去掉 library"));
    const json broken = Show({{}, 0, {"eAPI", "shell"}});
    CHECK(Has(broken["hint"], "支持库 eAPI、shell 的信息不规范"));
    CHECK(Has(Show({{Left()}, 1, {"eAPI"}})["hint"], "eAPI"));
}

void TestOverLimit() {
    commands::Result result;
    for (int i = 0; i < 20; ++i) {
        Command command = Left();
        command.explain += "这一句很长，\r\n而且分成了几行，用来确认列表里的说明会被截断，不会占掉太多内容，后面的文字不应该出现。";
        result.found.push_back(command);
    }
    result.total = 57;
    const json content = Show(result);
    CHECK(content["total"] == 57 && content["results"].size() == 20);
    CHECK(Has(content["hint"], "共 57 条，只列出前 20 条") && Has(content["hint"], "更具体的词"));
    const std::string line = At(content);
    CHECK(line.find('\n') == std::string::npos && line.ends_with("…") && !Has(line, "不应该出现"));
    CHECK(!Has(line, "超过长度时返回全部"));  // 多条时不给参数说明
    const std::string dumped = content.dump();
    std::size_t characters = 0;
    for (const char c : dumped) characters += (static_cast<unsigned char>(c) & 0xC0) != 0x80;
    std::printf("20 results: %zu characters, %zu bytes\n", characters, dumped.size());

    result.found.resize(3);
    result.total = 3;
    CHECK(!Show(result).contains("hint"));
}

void TestMixedList() {
    Command find = Make(Kind::kCommand, "寻找文本", "系统核心支持库", "返回一个文本在另一文本中首次出现的位置。");
    find.arguments = {{"被搜寻的文本", "文本型", "", ""},
                      {"欲寻找的文本", "文本型", "", ""},
                      {"起始搜寻位置", "整数型", "", "", true},
                      {"是否不区分大小写", "逻辑型", "", "假", true}};
    find.return_type = "整数型";
    Command method = Make(Kind::kMethod, "时钟.销毁", "系统核心支持库", "销毁本组件。");
    Command constant = Make(Kind::kConstant, "#引号", "系统核心支持库");
    constant.value = "“”";
    const json content = Show({{find, method, constant}, 3});
    CHECK(content["results"].size() == 3 && !content.contains("total") && !content.contains("hint"));
}

void TestSpecialCharacters() {
    Command command = Make(Kind::kCommand, "引号“命令”", "库\"A\"\\B", "路径 C:\\a｜\"b\"\t<>&\n𠮷😀");
    command.arguments = {{"参", "文本型", "", "“a\nb”", true}};
    const json content = Show({{command}, 1});
    CHECK(At(content) == "引号“命令” ([文本型 参=“a b”])｜库\"A\"\\B\n路径 C:\\a｜\"b\" <>& 𠮷😀");
    CHECK(json::parse(content.dump()) == content);
    // 截断不能切开多字节字符，否则 dump 会抛异常。
    std::string long_text;
    for (int i = 0; i < 60; ++i) long_text += "😀";
    command.explain = long_text;
    const json cut = Show({{command, command, command}, 3});
    CHECK(cut.dump().size() > 0 && At(cut).ends_with("😀…"));
}

void TestTool() {
    MainThread main_thread(nullptr, std::chrono::milliseconds(100));
    const Tool tool = MakeCommandTool(main_thread);
    CHECK(tool.name == "search_commands" && tool.read_only);
    CHECK(CheckArguments(tool.input_schema, {{"query", "取"}, {"library", "模块"}, {"limit", 100}}).empty());
    CHECK(!CheckArguments(tool.input_schema, json::object()).empty());
    CHECK(!CheckArguments(tool.input_schema, {{"query", "取"}, {"limit", 101}}).empty());
    CHECK(!CheckArguments(tool.input_schema, {{"query", "取"}, {"limit", 0}}).empty());
    CHECK(!CheckArguments(tool.input_schema, {{"query", "取"}, {"name", "x"}}).empty());
    // 测试程序不是易语言，应该明确拒绝，而不是去读内存。
    bool refused = false;
    try {
        tool.call(0, {{"query", "取"}});
    } catch (const ToolError& error) {
        refused = true;
        std::printf("%s\n", error.what());
    }
    CHECK(refused);
}

// 模块的数据类型、DLL 命令、全局变量和常量，数据是手写的。
void TestModuleDeclarations() {
    Command type = Make(Kind::kDataType, "点", "模块 示例模块", "平面上的点。");
    type.members = {{"横", "整数型"}, {"名称", "文本型"}, {"历史[10,2]", "整数型"}, {"数据[]", "字节型"}};
    CHECK(At(Show({{type}, 1})) ==
          "数据类型 点｜模块 示例模块\n平面上的点。\n成员：整数型 横、文本型 名称、整数型 历史[10,2]、字节型 数据[]");

    Command dll = Make(Kind::kDllCommand, "取光标位置", "模块 示例模块");
    dll.arguments = {{"位置", "点", "接收结果", "", false, true}};
    dll.return_type = "逻辑型";
    CHECK(At(Show({{dll}, 1})) == "取光标位置 (变量 点 位置) → 逻辑型｜模块 示例模块\n  位置：接收结果");

    Command global = Make(Kind::kGlobalVar, "缓存", "模块 示例模块", "说明。");
    global.return_type = "文本型[]";
    CHECK(At(Show({{global}, 1})) == "全局变量 文本型[] 缓存｜模块 示例模块\n说明。");

    Command constant = Make(Kind::kConstant, "#版本", "模块 示例模块");
    constant.value = "（文本，1234 字）“开头”…";
    CHECK(At(Show({{constant}, 1})) == "#版本 = （文本，1234 字）“开头”…｜模块 示例模块");
    CHECK(Show({{type, dll, global}, 3})["results"].size() == 3);
}

// 事件数组有两种结构：旧的 20 字节，新的 24 字节，靠每项的 EV_IS_VER2 区分。
void TestEvents() {
    const auto text = [](const char* value) { return const_cast<char*>(value); };
    EVENT_INFO old[3] = {};
    EVENT_INFO2 newer[3] = {};
    const char* const names[] = {"first", "second", "third"};
    for (int i = 0; i < 3; ++i) {
        old[i].m_szName = text(names[i]);
        old[i].m_szExplain = text("explain");
        newer[i].m_szName = text(names[i]);
        newer[i].m_szExplain = text("explain");
        newer[i].m_dwState = static_cast<DWORD>(EV_IS_VER2);
    }
    const std::vector<std::string> all = {"first", "second", "third"};
    CHECK(commands::EventNames(old, 3) == all);
    CHECK(commands::EventNames(newer, 3) == all);
    old[1].m_dwState = EV_IS_HIDED;
    CHECK((commands::EventNames(old, 3) == std::vector<std::string>{"first", "third"}));
    CHECK(commands::EventNames(nullptr, 3).empty() && commands::EventNames(old, 0).empty());
}

}  // namespace

int main() {
    TestData data;
    SetConsoleOutputCP(CP_UTF8);
    TestSingleAndTwo();
    TestMarks();
    TestKinds();
    TestMiss();
    TestOverLimit();
    TestMixedList();
    TestSpecialCharacters();
    TestTool();
    TestEvents();
    TestModuleDeclarations();
    return Failures();
}
