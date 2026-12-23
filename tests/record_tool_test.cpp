// 常量、图片和声音工具的参数换算、结果和标注。不需要 IDE。
#include <windows.h>

#include "arguments.h"
#include "check.h"
#include "ide/gbk.h"
#include "ide/record_format.h"
#include "record_tool.h"

using nlohmann::json;
using records::Type;

namespace {

void Print(const json& value) {
    std::printf("%s\n", value.dump().c_str());
}

void TestConstantJson() {
    const json number = ConstantJson({"端口", Type::kNumber, "19300", std::nullopt, false, "", "h1"});
    Print(number);
    CHECK((number == json{{"name", "端口"}, {"type", "number"}, {"value", "19300"}, {"item_hash", "h1"}}));
    const json longer = ConstantJson({"协议", Type::kLongText, "第一行\n\"二\"", 5000, true, "备注", "h2"});
    Print(longer);
    CHECK(longer["type"] == "long_text" && longer["length"] == 5000 && longer["public"] == true);
    CHECK(longer["comment"] == "备注" && longer["value"] == "第一行\n\"二\"");
    CHECK(!ConstantJson({"空的", Type::kEmpty, "", std::nullopt, false, "", "h"}).contains("value"));
    CHECK(ConstantJson({"空文本", Type::kText, "", std::nullopt, false, "", "h"})["value"] == "");
    CHECK(ConstantJson({"坏", Type::kInvalid, "1/3", std::nullopt, false, "", "h"})["type"] == "invalid");
}

void TestEdits() {
    const std::vector<records::ConstantEdit> edits = ConstantEdits(json::parse(R"([
        {"name": "甲", "type": "long_text", "value": "", "public": false, "comment": ""},
        {"name": "乙", "new_name": "丙", "item_hash": "h"},
        {"name": "丁", "item_hash": "h", "delete": true}
    ])"));
    CHECK(edits.size() == 3);
    CHECK(edits[0].type == Type::kLongText && edits[0].value == "" && edits[0].is_public == false && edits[0].comment == "");
    CHECK(edits[0].hash.empty() && !edits[0].remove && !edits[0].new_name);
    CHECK(!edits[1].type && !edits[1].value && !edits[1].is_public && !edits[1].comment && edits[1].new_name == "丙");
    CHECK(edits[2].remove && edits[2].hash == "h");
    bool refused = false;
    try {
        ConstantEdits(json::parse(R"([{"name": "甲", "delete": true, "value": "1"}])"));
    } catch (const ToolError& error) {
        refused = true;
        std::printf("%s\n", error.what());
    }
    CHECK(refused);
}

void TestResults() {
    records::ConstantsWritten written;
    written.items = {{"甲", Type::kNumber, "h1", true}, {"丙", Type::kText, "h2", false}, {"丁", std::nullopt, "", false}};
    const json result = ConstantsWrittenJson(written);
    Print(result);
    CHECK((result == json::parse(R"({"items": [
        {"name": "甲", "type": "number", "item_hash": "h1", "added": true},
        {"name": "丙", "type": "text", "item_hash": "h2"},
        {"name": "丁", "deleted": true}]})")));
    written.backup = R"(C:\备份\a.e)";
    CHECK(ConstantsWrittenJson(written)["backup"] == written.backup);

    const json resource = ResourceJson({project::PageType::kSound, "提示音", 1234, "wav", false, "", "h"});
    Print(resource);
    CHECK((resource == json{{"type", "sound"}, {"name", "提示音"}, {"size", 1234}, {"format", "wav"}, {"item_hash", "h"}}));
    const json picture = ResourceJson({project::PageType::kPicture, "图标", 0, "unknown", true, "说明", "h"});
    CHECK(picture["format"] == "unknown" && picture["type"] == "picture" && picture["public"] == true && picture["comment"] == "说明");

    const Workspace::Conflict conflict("“甲”的内容已经变了", {"甲", ".常量 甲, \"1\", , ", "abc", 1, 1}, true);
    const json latest = RecordConflictJson(conflict);
    Print(latest);
    CHECK(latest["name"] == "甲" && latest["item_hash"] == "abc" && latest.size() == 4);
}

void TestTools() {
    MainThread main_thread(nullptr, std::chrono::milliseconds(100));
    const auto workspace = std::make_shared<Workspace>(main_thread, nullptr, L"unused");
    const std::vector<Tool> tools = MakeRecordTools(main_thread, workspace);
    CHECK(tools.size() == 6);
    const char* const names[] = {"read_constants", "write_constants", "list_resources",
                                 "add_resource",   "export_resource", "delete_resource"};
    for (std::size_t i = 0; i < tools.size() && i < 6; ++i) {
        CHECK(tools[i].name == names[i]);
        CHECK(tools[i].read_only == (i == 0 || i == 2));
        CHECK(tools[i].destructive == (i == 5));
    }
    const json& write = tools[1].input_schema;
    CHECK(CheckArguments(write, {{"items", {{{"name", "甲"}, {"type", "number"}, {"value", "1"}}}}}).empty());
    CHECK(!CheckArguments(write, {{"items", json::array()}}).empty());
    CHECK(!CheckArguments(write, {{"items", {{{"value", "1"}}}}}).empty());
    CHECK(!CheckArguments(write, {{"items", {{{"name", "甲"}, {"value", 1}}}}}).empty());
    CHECK(!CheckArguments(write, {{"items", {{{"name", "甲"}, {"type", "invalid"}}}}}).empty());
    CHECK(!CheckArguments(write, {{"items", {{{"name", "甲"}, {"hash", "x"}}}}}).empty());
    CHECK(CheckArguments(tools[0].input_schema, json::object()).empty());
    CHECK(CheckArguments(tools[2].input_schema, {{"type", "sound"}}).empty());
    CHECK(!CheckArguments(tools[3].input_schema, {{"type", "picture"}, {"name", "甲"}}).empty());
    CHECK(!CheckArguments(tools[5].input_schema, {{"type", "picture"}, {"name", "甲"}}).empty());
    for (const char* part : {"#旧名称", "不要先删再加", "全部不改", "支持库的常量重名", "长文本", "大整数"}) {
        CHECK(tools[1].description.find(part) != std::string::npos);
    }
    // 测试程序不是易语言，应该明确拒绝，而不是去读写内存。
    for (const Tool& tool : tools) {
        bool refused = false;
        try {
            tool.call(0, json::object());
        } catch (const ToolError&) {
            refused = true;
        }
        CHECK(refused);
    }
}

// value 是 GBK。
project::Record Stored(const char* name, Type type, const std::string& value, std::uint16_t flags = 0) {
    record_format::Record record;
    record.flags = flags;
    std::string bad;
    record.name = *Utf8ToGbk(name, bad);
    CHECK(record_format::SetValue(type, value, record).empty());
    return {0, record_format::Join(record)};
}

void TestTextLengths() {
    std::string bad;
    const auto gbk = [&](const char* text) { return *Utf8ToGbk(text, bad); };
    const std::vector<project::Record> records = {
        Stored("英文", Type::kLongText, "ab\r\ncd\r\n"),                 // 6 个字，IDE 写 8
        Stored("", Type::kEmpty, ""),                                    // 没有名称的行不在页里
        Stored("中文", Type::kLongText, gbk("甲乙\r\n丙")),                 // 4 个字，IDE 写 8
        Stored("模块的", Type::kLongText, "xxxxxxxxx", record_format::kHidden),
        Stored("像标记", Type::kText, gbk("<文本长度: 5>")),
        Stored("同名", Type::kLongText, gbk("一二")),
        Stored("空的", Type::kLongText, ""),
        Stored("同名", Type::kLongText, gbk("a中\r\n")),
        Stored("对不上", Type::kLongText, gbk("甲")),
    };
    std::string page =
        ".版本 2\n\n"
        ".常量 英文, \"<文本长度: 8>\", 公开, 备注里有\"<文本长度: 8>\"\n"
        ".常量 中文, \"<文本长度: 8>\"\n"
        ".常量 像标记, \"“<文本长度: 5>”\"\n"
        ".常量 同名, \"<文本长度: 4>\"\n"
        ".常量 空的, \"<文本长度: 0>\"\n"
        ".常量 同名, \"<文本长度: 5>\"\n"
        ".常量 对不上, \"<文本长度: 2>\"\n"
        ".常量 对不上, \"<文本长度: 2>\"\n"
        ".常量 不认识的, \"<文本长度: 2>\"\n";
    const auto lines = record_format::ShowTextLengths(page, records);
    std::printf("%s\n", page.c_str());
    CHECK(page ==
          ".版本 2\n\n"
          ".常量 英文, \"<文本长度: 6>\", 公开, 备注里有\"<文本长度: 8>\"\n"
          ".常量 中文, \"<文本长度: 4>\"\n"
          ".常量 像标记, \"“<文本长度: 5>”\"\n"
          ".常量 同名, \"<文本长度: 2>\"\n"
          ".常量 空的, \"<文本长度: 0>\"\n"
          ".常量 同名, \"<文本长度: 3>\"\n"
          ".常量 对不上, \"<文本长度: 2>\"\n"
          ".常量 对不上, \"<文本长度: 2>\"\n"
          ".常量 不认识的, \"<文本长度: 2>\"\n");
    CHECK((lines == std::map<int, std::size_t>{{3, 0}, {4, 2}, {6, 5}, {7, 6}, {8, 7}}));
}

}  // namespace

int main() {
    TestData data;
    SetConsoleOutputCP(CP_UTF8);
    TestConstantJson();
    TestEdits();
    TestResults();
    TestTextLengths();
    TestTools();
    return Failures();
}
