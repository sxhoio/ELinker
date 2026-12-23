#include "arguments.h"
#include "record_tool.h"

#include <optional>
#include <string>
#include <utility>

#include "text.h"
#include "tool_support.h"

using nlohmann::json;
using records::Type;

namespace {

constexpr struct {
    Type type;
    const char* name;
} kTypes[] = {
    {Type::kNumber, "number"}, {Type::kText, "text"},   {Type::kLongText, "long_text"},
    {Type::kLogic, "logic"},   {Type::kDate, "date"},   {Type::kEmpty, "empty"},
    {Type::kInvalid, "invalid"},  // 只会读到
};

const char* TypeName(Type type) {
    for (const auto& each : kTypes) {
        if (each.type == type) {
            return each.name;
        }
    }
    return "invalid";
}

Type ParseType(const std::string& name) {
    for (const auto& each : kTypes) {
        if (name == each.name) {
            return each.type;
        }
    }
    return Type::kInvalid;  // 参数已经按 enum 核对过，走不到
}

const char* KindName(project::PageType type) {
    return type == project::PageType::kSound ? "sound" : "picture";
}

project::PageType ParseKind(const json& name) {
    return name == "sound" ? project::PageType::kSound : project::PageType::kPicture;
}

std::filesystem::path FilePath(const json& arguments) {
    return FromUtf8(arguments.at("file_path").get<std::string>());
}

void AddBackup(json& result, const std::string& backup) {
    if (!backup.empty()) {
        result["backup"] = backup;
    }
}

template <class T>
std::optional<T> Optional(const json& object, const char* key) {
    const auto found = object.find(key);
    return found == object.end() ? std::nullopt : std::optional<T>(found->get<T>());
}

// ---------------------------------------------------------------- 各个工具

json ReadConstants(Workspace& workspace, const json& arguments) {
    json constants = json::array();
    for (const records::Constant& constant :
         workspace.ReadConstants(arguments.value("filter", ""), arguments.value("full", false))) {
        constants.push_back(ConstantJson(constant));
    }
    return JsonObject({{"constants", std::move(constants)}});
}

json WriteConstants(Workspace& workspace, const json& arguments) {
    return ConstantsWrittenJson(workspace.WriteConstants(ConstantEdits(arguments.at("items"))));
}

json ListResources(Workspace& workspace, const json& arguments) {
    std::optional<project::PageType> type;
    if (arguments.contains("type")) {
        type = ParseKind(arguments["type"]);
    }
    json resources = json::array();
    for (const records::Resource& resource : workspace.ListResources(type)) {
        resources.push_back(ResourceJson(resource));
    }
    return JsonObject({{"resources", std::move(resources)}});
}

json AddResource(Workspace& workspace, const json& arguments) {
    const records::ResourceFile file = {ParseKind(arguments.at("type")),
                                        arguments.at("name"),
                                        FilePath(arguments),
                                        Optional<std::string>(arguments, "comment"),
                                        Optional<bool>(arguments, "public"),
                                        arguments.value("item_hash", "")};
    const records::ResourceWritten written = workspace.AddResource(file);
    json result = ResourceJson(written.resource);
    result["replaced"] = written.replaced;
    AddBackup(result, written.backup);
    return result;
}

json ExportResource(Workspace& workspace, const json& arguments) {
    json result = ResourceJson(
        workspace.ExportResource(ParseKind(arguments.at("type")), arguments.at("name"), FilePath(arguments)));
    result["file_path"] = arguments["file_path"];
    return result;
}

json DeleteResource(Workspace& workspace, const json& arguments) {
    const project::PageType type = ParseKind(arguments.at("type"));
    const std::string name = arguments.at("name");
    json result = JsonObject({{"type", KindName(type)}, {"name", name}, {"deleted", true}});
    AddBackup(result, workspace.DeleteResource(type, name, arguments.at("item_hash")));
    return result;
}

constexpr WorkspaceTool kTools[] = {
    {"read_constants", "读取常量",
     "列出工程里的常量：名称、类型、值、备注和 item_hash；public 只在公开时出现。item_hash 只用于 write_constants。"
     "超过 100 个字的文本默认只给开头 100 字，length 是全文字数（常量页的 <文本长度: N> 是 GBK 字节数，换行算 2）；要全文时用 full，最好同时用 filter 限定。"
     "type 为 invalid 表示填的内容 IDE 不认识。代码里用“#名称”引用。",
     R"({"additionalProperties":false,"type":"object","properties":{
       "filter":{"description":"只列出名称匹配的常量。* 代表任意多个字符，? 代表一个字符，不区分英文大小写","type":"string"},
       "full":{"description":"为 true 时长文本给全文。默认 false","type":"boolean"}}})",
     ReadConstants, kRecordConflict},
    {"write_constants", "写入常量",
     "新增、修改、删除常量，含长文本常量。一批改动要么全部成功，要么全部不改，是一步撤销；不保存工程。"
     "修改和删除已有常量要带 item_hash，有一项对不上就都不改，错误里带有最新内容。"
     "要改值或改名就直接改，不要先删再加，否则旧引用以后不会跟着改名。"
     "改名：编译检查过的代码会自动用新名称。但某个子程序只要被工具写过、还没编译，它里面所有的引用都不会跟着改名，"
     "包括原来编译过的行。改名后用 search_code 搜一遍“#旧名称”。"
     "删除：代码里仍显示旧名称，编译时报错并给出行号。"
     "名称不能和图片、声音、模块或支持库的常量重名。带换行的文本自动存成长文本；存成数值会变样的大整数会被拒绝，改用 text。",
     R"({"additionalProperties":false,"required":["items"],"type":"object","properties":{
       "items":{"description":"要做的改动，1 到 200 项，每个常量只出现一次","maxItems":200,"minItems":1,"type":"array",
        "items":{"additionalProperties":false,"required":["name"],"type":"object","properties":{
         "comment":{"description":"备注，不能换行","type":"string"},
         "delete":{"description":"为 true 时删除，这时只给 name 和 item_hash","type":"boolean"},
         "item_hash":{"description":"read_constants 或上一次写入返回的 item_hash。修改和删除已有常量时必须有","type":"string"},
         "name":{"description":"常量现在的名称（不带 #）。没有这个常量又没给 item_hash 时是新增","type":"string"},
         "new_name":{"description":"改成的名称","type":"string"},
         "public":{"description":"是否公开","type":"boolean"},
         "type":{"description":"数值、文本、长文本、逻辑、日期、空。新增并给出 value 时必须指定，修改时默认不变","enum":["number","text","long_text","logic","date","empty"],"type":"string"},
         "value":{"description":"值，一律写成字符串：数值如 \"-3.5\"；逻辑是 \"真\" 或 \"假\"；日期如 \"2026-01-02 03:04:05\"；文本直接写内容，不加引号","type":"string"}}}}}})",
     WriteConstants, kChanges | kNeedsNoDialog | kRecordConflict},
    {"list_resources", "列出图片和声音",
     "列出工程里的图片和声音：名称、大小（字节）、按文件头识别的真实格式、备注和 item_hash。"
     "里面可以放任意文件。format 为 image_list 的是图片组，只能列出和导出；unknown 是认不出。"
     "item_hash 由名称、公开状态、备注和内容一起算出，不是文件的 SHA-256，只能交给 add_resource 和 delete_resource。",
     R"({"additionalProperties":false,"type":"object","properties":{
       "type":{"description":"只列图片或声音。默认都列","enum":["picture","sound"],"type":"string"}}})",
     ListResources, kRecordConflict},
    {"add_resource", "加入图片或声音",
     "把一个文件加成图片或声音资源，原样保存，不检查也不转换格式。单个文件最大 64 MB，图片、声音和常量合计最大 128 MB。"
     "加入大文件会挤掉用户更早的撤销步骤，但最近一步总能撤销。"
     "同名的已经存在时要带上它的 item_hash 才会替换内容，代码里的引用不受影响；不要先删再加。"
     "图片组只能列出和导出；加入以 MITL 开头的文件会变成图片组，之后不能再用工具替换或删除。"
     "名称不能和常量重名。只改 IDE 里的工程，不保存。",
     R"({"additionalProperties":false,"required":["type","name","file_path"],"type":"object","properties":{
       "comment":{"description":"备注，不能换行。替换时不给就保持不变","type":"string"},
       "file_path":{"description":"文件的完整路径","type":"string"},
       "item_hash":{"description":"要替换已有资源时，它的 item_hash","type":"string"},
       "name":{"description":"资源名称，和 list_resources 返回的一致，不区分英文大小写","type":"string"},
       "public":{"description":"是否公开。替换时不给就保持不变","type":"boolean"},
       "type":{"description":"picture 是图片，sound 是声音","enum":["picture","sound"],"type":"string"}}})",
     AddResource, kChanges | kNeedsNoDialog | kRecordConflict},
    {"export_resource", "导出图片或声音",
     "把一个图片或声音资源原样写成文件。目录要已经存在；同名文件已存在时不覆盖，报错。",
     R"({"additionalProperties":false,"required":["type","name","file_path"],"type":"object","properties":{
       "file_path":{"description":"文件的完整路径","type":"string"},
       "name":{"description":"资源名称，和 list_resources 返回的一致，不区分英文大小写","type":"string"},
       "type":{"description":"picture 是图片，sound 是声音","enum":["picture","sound"],"type":"string"}}})",
     ExportResource, kChanges | kRecordConflict},
    {"delete_resource", "删除图片或声音",
     "删除一个图片或声音资源，要带 item_hash。代码里仍显示旧名称，编译时报错并给出行号，删之前可以用 search_code 查谁在用。"
     "图片组不能删除。只想换内容时用 add_resource 替换，不要先删再加，否则旧引用以后不会跟着改名。",
     R"({"additionalProperties":false,"required":["type","name","item_hash"],"type":"object","properties":{
       "item_hash":{"description":"list_resources 或 add_resource 返回的 item_hash","type":"string"},
       "name":{"description":"资源名称，和 list_resources 返回的一致，不区分英文大小写","type":"string"},
       "type":{"description":"picture 是图片，sound 是声音","enum":["picture","sound"],"type":"string"}}})",
     DeleteResource, kChanges | kNeedsNoDialog | kDestructive | kRecordConflict},
};

}  // namespace

std::vector<records::ConstantEdit> ConstantEdits(const json& items) {
    std::vector<records::ConstantEdit> edits;
    for (const json& item : items) {
        records::ConstantEdit edit;
        edit.name = item.at("name");
        if (item.contains("type")) {
            edit.type = ParseType(item["type"]);
        }
        edit.value = Optional<std::string>(item, "value");
        edit.new_name = Optional<std::string>(item, "new_name");
        edit.is_public = Optional<bool>(item, "public");
        edit.comment = Optional<std::string>(item, "comment");
        edit.hash = item.value("item_hash", "");
        edit.remove = item.value("delete", false);
        if (edit.remove && (edit.type || edit.value || edit.new_name || edit.is_public || edit.comment)) {
            throw ToolError("“" + edit.name + "”要删除，就只给 name、item_hash 和 delete。所有项都没有修改。");
        }
        edits.push_back(std::move(edit));
    }
    return edits;
}

json ConstantJson(const records::Constant& constant) {
    json result = JsonObject({{"name", constant.name}, {"type", TypeName(constant.type)}, {"item_hash", constant.hash}});
    if (constant.type != Type::kEmpty) {
        result["value"] = constant.value;
    }
    if (constant.full_length) {
        result["length"] = *constant.full_length;  // value 只是开头
    }
    if (constant.is_public) {
        result["public"] = true;
    }
    if (!constant.comment.empty()) {
        result["comment"] = constant.comment;
    }
    return result;
}

json ConstantsWrittenJson(const records::ConstantsWritten& written) {
    json items = json::array();
    for (const records::ConstantsWritten::Item& item : written.items) {
        json each = JsonObject({{"name", item.name}});
        if (!item.type) {
            each["deleted"] = true;
        } else {
            each["type"] = TypeName(*item.type);
            each["item_hash"] = item.hash;
            if (item.added) {
                each["added"] = true;
            }
        }
        items.push_back(std::move(each));
    }
    json result = JsonObject({{"items", std::move(items)}});
    AddBackup(result, written.backup);
    return result;
}

json ResourceJson(const records::Resource& resource) {
    json result = JsonObject({{"type", KindName(resource.type)},
                   {"name", resource.name},
                   {"size", resource.size},
                   {"format", resource.format},
                   {"item_hash", resource.hash}});
    if (resource.is_public) {
        result["public"] = true;
    }
    if (!resource.comment.empty()) {
        result["comment"] = resource.comment;
    }
    return result;
}

json RecordConflictJson(const Workspace::Conflict& conflict) {
    return JsonObject({{"name", conflict.latest.name},
            {"text", conflict.latest.text},
            {"item_hash", conflict.latest.hash},
            {"error", Sentence(conflict.what())}});
}

std::vector<Tool> MakeRecordTools(MainThread& main_thread, std::shared_ptr<Workspace> workspace) {
    std::vector<Tool> tools;
    AddWorkspaceTools(tools, kTools, main_thread, workspace);
    return tools;
}
