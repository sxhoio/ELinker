#include "command_tool.h"

#include <algorithm>
#include <string_view>

#include "arguments.h"
#include "ide/gbk.h"
#include "tool_support.h"

using nlohmann::json;

namespace {

using commands::Argument;
using commands::Command;

constexpr int kDefaultLimit = 20;
constexpr std::size_t kFullCount = 2;      // 结果不超过这么多条时给完整说明
constexpr std::size_t kBriefExplain = 50;  // 一行里的说明和常量值最多几个字
constexpr char kSeparator[] = "｜";

// ---------------------------------------------------------------- 文字

// 换行和制表符换成一个空格，保证不会把一条拆成几行。
std::string OneLine(std::string_view text) {
    std::string line;
    bool blank = false;
    for (const char c : text) {
        if (c == '\r' || c == '\n' || c == '\t' || c == ' ') {
            blank = !line.empty();
        } else {
            if (blank) {
                line += ' ';
                blank = false;
            }
            line += c;
        }
    }
    return line;
}

// 超过 kBriefExplain 个字时截断。按 UTF-8 的字符算，不会截出半个字。
std::string Brief(std::string_view text) {
    std::string line = OneLine(text);
    std::size_t count = 0;
    for (std::size_t i = 0; i < line.size(); ++i) {
        if ((static_cast<unsigned char>(line[i]) & 0xC0) != 0x80 && ++count > kBriefExplain) {
            line.resize(i);
            return line + "…";
        }
    }
    return line;
}

std::string Join(const std::vector<std::string>& parts, const char* separator) {
    std::string text;
    for (const std::string& part : parts) {
        text += (text.empty() ? "" : separator) + part;
    }
    return text;
}

// ---------------------------------------------------------------- 一条结果

// 例如“[变量 整数型[] 位置=0]”：[] 包住的可以省略，“变量”要传变量，类型后的 [] 要传数组。
std::string ArgumentText(const Argument& argument) {
    std::string text = argument.by_reference ? "变量 " : "";
    text += argument.type + (argument.array ? "[]" : "");
    if (!argument.name.empty()) {
        text += " " + argument.name;
    }
    if (!argument.default_value.empty()) {
        text += "=" + OneLine(argument.default_value);
    }
    return argument.optional ? "[" + text + "]" : text;
}

std::string Signature(const Command& command, bool full) {
    switch (command.kind) {
        case Command::Kind::kDataType: return "数据类型 " + command.name;
        case Command::Kind::kConstant: {
            if (command.value.empty()) {
                return command.name;
            }
            return command.name + " = " + (full ? OneLine(command.value) : Brief(command.value));
        }
        case Command::Kind::kGlobalVar: return "全局变量 " + command.return_type + " " + command.name;
        default: break;
    }
    std::vector<std::string> arguments;
    for (const Argument& argument : command.arguments) {
        arguments.push_back(ArgumentText(argument));
    }
    if (command.repeat_last && !arguments.empty()) {
        arguments.push_back("…");
    }
    std::string text = command.name + " (" + Join(arguments, ", ") + ")";
    if (!command.return_type.empty()) {
        text += " → " + command.return_type;
    }
    return text;
}

std::string Line(const Command& command) {
    std::string line = Signature(command, false) + kSeparator + command.library;
    if (const std::string explain = Brief(command.explain); !explain.empty()) {
        line += kSeparator + explain;
    }
    return line;
}

// 枚举的“类型”是取值，写成“名称=值”；其他成员写成“类型 名称”。
std::string Members(const std::vector<commands::Member>& members) {
    const bool is_enum = std::ranges::all_of(members, [](const commands::Member& member) {
        return !member.type.empty() && member.type.find_first_not_of("-0123456789") == std::string::npos;
    });
    std::vector<std::string> parts;
    for (const commands::Member& member : members) {
        parts.push_back(is_enum ? member.name + "=" + member.type
                        : member.type.empty() ? member.name
                                              : member.type + " " + member.name);
    }
    return (is_enum ? "取值：" : "成员：") + Join(parts, "、");
}

std::string Full(const Command& command) {
    std::string text = Signature(command, true) + kSeparator + command.library;
    const auto add = [&](const std::string& line) { text += "\n" + line; };
    if (const std::string explain = OneLine(command.explain); !explain.empty()) {
        add(explain);
    }
    // 名称、类型、默认值已经在签名里，这里只补有说明的参数。
    for (const Argument& argument : command.arguments) {
        if (const std::string explain = OneLine(argument.explain); !explain.empty()) {
            add("  " + (argument.name.empty() ? argument.type : argument.name) + "：" + explain);
        }
    }
    if (!command.members.empty()) {
        add(Members(command.members));
    }
    if (!command.properties.empty()) {
        add("属性：" + Join(command.properties, "、"));
    }
    if (!command.methods.empty()) {
        add("方法：" + Join(command.methods, "、"));
    }
    if (!command.events.empty()) {
        add("事件：" + Join(command.events, "、"));
    }
    return text;
}

// 当前没有打开工程时返回 null。这时仍然可以查支持库。
json ProjectPathIfAny(MainThread& main_thread) {
    return Explain([&]() -> json {
        try {
            return ProjectPathOf(main_thread);
        } catch (const project::Error& error) {
            if (error.reason != project::Error::Reason::kNoProject) {
                throw;
            }
            return nullptr;
        }
    });
}

}  // namespace

json CommandResultJson(const commands::Query& query, const commands::Result& result) {
    const bool full = result.found.size() <= kFullCount;
    json results = json::array();
    for (const Command& command : result.found) {
        results.push_back(full ? Full(command) : Line(command));
    }
    json content = JsonObject({{"results", std::move(results)}});

    std::string hint;
    if (result.total == 0) {
        hint = "没有找到。可能是词不对，也可能是提供它的支持库没有在当前工程里勾选，或者模块没有引用。";
        hint += query.library.empty() ? "换个更短的词再试；" : "去掉 library 或换个更短的词再试；";
        hint += "仍然没有就告诉用户，不要自己编命令名和参数。";
    } else if (result.total > static_cast<int>(result.found.size())) {
        content["total"] = result.total;
        hint = "共 " + std::to_string(result.total) + " 条，只列出前 " + std::to_string(result.found.size()) +
               " 条。没有要找的就换更具体的词，或用 library 限定支持库。";
    }
    if (!result.unreadable.empty()) {
        hint += "支持库 " + Join(result.unreadable, "、") + " 的信息不规范，没能查完，结果里可能缺少它的内容。";
    }
    if (!hint.empty()) {
        content["hint"] = hint;
    }
    return content;
}

Tool MakeCommandTool(MainThread& main_thread) {
    return {
        "search_commands", "查命令",
        "查当前工程能用的支持库命令、对象方法、数据类型、常量，以及所引用模块的公开子程序、类方法、数据类型、"
        "DLL 命令、常量和全局变量（所属库写成“模块 模块名”）。"
        "写代码时用到没有把握的命令或类型，先查它，不要猜名称、成员和参数。工程自己的声明用 search_code 查。"
        "results 每项格式为“名称 (参数类型 参数名, …) → 返回类型｜所属库｜说明”：[ ] 里的参数可以省略；"
        "“变量”表示必须传变量，命令会改写它；类型后的 [] 表示要传数组；“…”表示最后一个参数可以重复。"
        "“类型.方法”是对象方法，写代码时把类型名换成变量名；常量带开头的 #。"
        "结果不超过两条时给出完整说明（含各参数说明、数据类型的成员和方法）；要看某一条的完整说明，"
        "用它的完整名称查询并把 limit 设为 1。",
        [&main_thread](int, const json& arguments) {
            RequireNotCompiling();
            RequireSupportedIde();
            commands::Query query;
            query.text = arguments.at("query").get<std::string>();
            query.library = arguments.value("library", "");
            if (query.library.find_first_not_of(" \t") == std::string::npos) {
                query.library.clear();
            }
            query.limit = arguments.value("limit", kDefaultLimit);
            // 路径要先取，和读写工具一致。
            const json project_path = ProjectPathIfAny(main_thread);
            json content = CommandResultJson(query, Explain([&] { return commands::Search(main_thread, query); }));
            if (!project_path.is_null()) {
                content["project_path"] = project_path;
            }
            return content;
        },
        ParseJson(R"({"additionalProperties":false,"required":["query"],"type":"object","properties":{
          "library":{"description":"只查名称或文件名里含有它的支持库；“模块”表示只查模块，写模块名只查这个模块。默认查全部","type":"string"},
          "limit":{"description":"最多返回多少条，默认 20","maximum":100,"minimum":1,"type":"integer"},
          "query":{"description":"要找的名称或说明里的词，例如“取文本左边”“取长度”“时钟”。几个词用空格隔开，要全部命中；查对象方法可以写“类型.方法”","type":"string"}}})"),
    };
}
