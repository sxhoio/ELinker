#include "export_tool.h"

#include <algorithm>
#include <map>
#include <string_view>

namespace export_text {
namespace {

using Kind = commands::Command::Kind;

const char* TypeName(records::Type type) {
    switch (type) {
        case records::Type::kNumber: return "数值";
        case records::Type::kText: return "文本";
        case records::Type::kLongText: return "长文本";
        case records::Type::kLogic: return "逻辑";
        case records::Type::kDate: return "日期";
        case records::Type::kEmpty: return "空";
        default: return "无法识别";
    }
}

// 文本值的每一行前面加“|”，边界就不会和内容里的引号、换行、标题混在一起。
void Block(std::string& text, std::string_view value) {
    text += "值:\n";
    for (;;) {
        const std::size_t end = value.find('\n');
        text += "    |";
        text += value.substr(0, end);
        text += '\n';
        if (end == value.npos) {
            return;
        }
        value.remove_prefix(end + 1);
    }
}

// 备注里万一有换行，续行缩进，不会被当成别的声明。
std::string OneLine(const std::string& text) {
    std::string line;
    for (const char c : text) {
        if (c == '\n') {
            line += "\\n";
        } else if (c != '\r') {
            line += c;
        }
    }
    return line;
}

// “.类别 名称, 第二项, …”，末尾空着的项省掉。
void Declare(std::string& text, std::string_view kind, std::initializer_list<std::string_view> fields) {
    std::size_t used = fields.size();
    while (used > 1 && (fields.begin() + used - 1)->empty()) {
        --used;
    }
    text += kind;
    for (std::size_t i = 0; i < used; ++i) {
        text += i ? ", " : " ";
        text += fields.begin()[i];
    }
    text += '\n';
}

// “整数型[10]”拆成类型和维数。
std::pair<std::string, std::string> Dimensions(const std::string& name) {
    const std::size_t open = name.rfind('[');
    if (open == std::string::npos || !name.ends_with(']')) {
        return {name, {}};
    }
    const std::string inside = name.substr(open + 1, name.size() - open - 2);
    return {name.substr(0, open), "\"" + (inside.empty() ? std::string("0") : inside) + "\""};
}

void Arguments(std::string& text, const commands::Command& command) {
    for (const commands::Argument& argument : command.arguments) {
        std::string flags = argument.by_reference ? "参考" : "";
        if (argument.optional) {
            flags += flags.empty() ? "可空" : " 可空";
        }
        if (argument.array) {
            flags += flags.empty() ? "数组" : " 数组";
        }
        Declare(text, "    .参数", {argument.name, argument.type, flags, OneLine(argument.explain)});
    }
}

std::string Bare(const std::string& constant) {
    return constant.starts_with('#') ? constant.substr(1) : constant;
}

}  // namespace

std::string Constants(const std::vector<records::Constant>& constants) {
    if (constants.empty()) {
        return {};
    }
    std::string text =
        "' 工程常量，代码里用“#名称”引用。文本和长文本的值逐行列出，每行开头的“|”不是内容；最后一行只有“|”表示以换行结尾。\n";
    for (const records::Constant& constant : constants) {
        text += "\n[常量] " + constant.name + "\n类型: " + TypeName(constant.type) + "\n公开: " +
                (constant.is_public ? "是" : "否") + "\n备注: " + OneLine(constant.comment) + "\n";
        if (constant.type == records::Type::kText || constant.type == records::Type::kLongText ||
            constant.type == records::Type::kInvalid) {
            Block(text, constant.value);
        } else if (constant.type != records::Type::kEmpty) {
            text += "值: " + constant.value + "\n";
        }
    }
    return text;
}

std::string Resources(const std::vector<Resource>& resources) {
    std::string text;
    for (const Resource& resource : resources) {
        text += (text.empty() ? "" : "\n") + std::string("[资源] ") + resource.file + "\n名称: " + resource.name +
                "\n格式: " + resource.format + "\n大小: " + std::to_string(resource.size) + "\n公开: " +
                (resource.is_public ? "是" : "否") + "\n备注: " + OneLine(resource.comment) + "\n" +
                (resource.missing ? "状态: 没有写出\n" : "");
    }
    return text;
}

std::string Module(const std::string& name, const commands::ModuleContents& contents) {
    std::string constants, globals, types, dlls, subs;
    std::map<std::string, std::string> classes;  // 类名 → 它的公开方法
    for (const std::string& each : contents.classes) {
        classes[each];
    }
    for (const commands::Command& command : contents.items) {
        const std::string explain = OneLine(command.explain);
        switch (command.kind) {
            case Kind::kConstant:
                if (command.text_value) {
                    constants += "\n[常量] " + Bare(command.name) + "\n备注: " + explain + "\n";
                    Block(constants, command.value);
                } else if (command.value.starts_with("（图片") || command.value.starts_with("（声音")) {
                    // 模块里的图片和声音，只记大小。
                    Declare(constants, command.value.starts_with("（图片") ? ".图片" : ".声音",
                            {Bare(command.name), "公开", explain.empty() ? command.value : explain + command.value});
                } else {
                    Declare(constants, ".常量", {Bare(command.name), "\"" + command.value + "\"", "公开", explain});
                }
                break;
            case Kind::kGlobalVar: {
                const auto [type, dimensions] = Dimensions(command.return_type);
                Declare(globals, ".全局变量", {command.name, type, "公开", dimensions, explain});
                break;
            }
            case Kind::kDataType:
                types += "\n";
                Declare(types, ".数据类型", {command.name, "公开", explain});
                for (const commands::Member& member : command.members) {
                    const auto [member_name, dimensions] = Dimensions(member.name);
                    Declare(types, "    .成员", {member_name, member.type, "", dimensions, OneLine(member.explain)});
                }
                break;
            case Kind::kDllCommand:
                dlls += "\n";
                Declare(dlls, ".DLL命令", {command.name, command.return_type, "\"" + command.library_file + "\"",
                                          "\"" + command.entry + "\"", "公开", explain});
                Arguments(dlls, command);
                break;
            default: {
                const std::size_t dot = command.kind == Kind::kModuleMethod ? command.name.find('.') : std::string::npos;
                std::string& target = dot == std::string::npos ? subs : classes[command.name.substr(0, dot)];
                target += "\n";
                Declare(target, ".子程序", {dot == std::string::npos ? command.name : command.name.substr(dot + 1),
                                            command.return_type, "公开", explain});
                Arguments(target, command);
                break;
            }
        }
    }
    std::string text;
    const auto section = [&](const char* title, const std::string& body) {
        if (!body.empty()) {
            text += std::string("\n' ======== ") + title + " ========\n" + body;
        }
    };
    section("常量", constants);
    section("全局变量", globals);
    section("数据类型", types);
    section("DLL命令", dlls);
    section("子程序", subs);
    for (const auto& [type, methods] : classes) {
        text += "\n' ======== 类 ========\n.程序集 " + type + ", , 公开\n" + methods;
    }
    return text.empty() ? text : "' 模块“" + name + "”的公开内容（只有声明，没有代码）\n" + text;
}

std::string References(const std::vector<modules::LibraryRef>& libraries, const std::vector<ModuleRef>& modules) {
    std::string text;
    if (!libraries.empty()) {
        text += "' 支持库\n";
        for (const modules::LibraryRef& library : libraries) {
            text += library.file + (library.name.empty() ? "" : "  " + library.name) +
                    (library.loaded ? "" : "  （没有加载）") + "\n";
        }
    }
    if (!modules.empty()) {
        text += std::string(text.empty() ? "" : "\n") + "' 模块\n";
        for (const ModuleRef& module : modules) {
            text += "名称: " + module.name + "\n路径: " + module.path + "\n文件存在: " + (module.exists ? "是" : "否") + "\n" +
                    (module.file.empty() ? "" : "内容: " + module.file + "\n");
        }
    }
    return text;
}

}  // namespace export_text
