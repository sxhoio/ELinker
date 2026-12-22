// add_page、delete_page 的结果、参数和标注。不需要 IDE。
#include <windows.h>

#include "arguments.h"
#include "check.h"
#include "page_tool.h"

using nlohmann::json;

namespace {

void TestResults() {
    Workspace::WriteResult written;
    // 页面建好了但没有 hash：仍然算成功，并说明情况。
    const json unhashed = AddPageJson("甲", Workspace::WriteResult{});
    CHECK(unhashed["page"] == "甲" && !unhashed.contains("hash"));
    CHECK(unhashed["warning"].get<std::string>().find("已经建好") != std::string::npos);
    written.hash = "abc";
    json result = AddPageJson("工具集", written);
    std::printf("%s\n", result.dump().c_str());
    CHECK((result == json{{"page", "工具集"}, {"hash", "abc"}}));
    result = DeletePageJson("工具集", Workspace::WriteResult{});
    std::printf("%s\n", result.dump().c_str());
    CHECK((result == json{{"page", "工具集"}, {"deleted", true}}));
    written.backup = R"(C:\备份\a "1".e)";
    CHECK(AddPageJson("类_甲", written)["backup"] == written.backup);
    CHECK(DeletePageJson("类_甲", written)["backup"] == written.backup);
    CHECK(json::parse(DeletePageJson("类_甲", written).dump())["page"] == "类_甲");
}

void TestTools() {
    MainThread main_thread(nullptr, std::chrono::milliseconds(100));
    const auto workspace = std::make_shared<Workspace>(main_thread, nullptr, L"unused");
    const std::vector<Tool> tools = MakePageTools(main_thread, workspace);
    CHECK(tools.size() == 2);
    const Tool& add = tools[0];
    const Tool& remove = tools[1];
    CHECK(add.name == "add_page" && !add.read_only && !add.destructive);
    CHECK(remove.name == "delete_page" && !remove.read_only && remove.destructive);
    CHECK(CheckArguments(add.input_schema, {{"type", "class"}, {"name", "甲"}}).empty());
    CHECK(CheckArguments(add.input_schema, {{"type", "assembly"}, {"name", "甲"}, {"text", ""}}).empty());
    CHECK(!CheckArguments(add.input_schema, {{"type", "form"}, {"name", "甲"}}).empty());
    CHECK(!CheckArguments(add.input_schema, {{"name", "甲"}}).empty());
    CHECK(!CheckArguments(add.input_schema, {{"type", "class"}}).empty());
    CHECK(CheckArguments(remove.input_schema, {{"page", "甲"}, {"base_hash", "0"}}).empty());
    CHECK(!CheckArguments(remove.input_schema, {{"page", "甲"}}).empty());
    CHECK(!CheckArguments(remove.input_schema, {{"page", "甲"}, {"base_hash", "0"}, {"dry_run", true}}).empty());
    for (const char* part : {"search_code", "restore_page", "窗口程序集和固定表不能删"}) {
        CHECK(remove.description.find(part) != std::string::npos);
    }
    for (const char* part : {"全角空格", "write_page", "_初始化", "不会打开新页"}) {
        CHECK(add.description.find(part) != std::string::npos);
    }
    // 测试程序不是易语言，应该明确拒绝，而不是去读写内存。
    for (const Tool& tool : tools) {
        bool refused = false;
        try {
            tool.call(0, {{"type", "class"}, {"name", "甲"}, {"page", "甲"}, {"base_hash", "0"}});
        } catch (const ToolError& error) {
            refused = true;
            std::printf("%s\n", error.what());
        }
        CHECK(refused);
    }

    // 客户端看到的标注。
    McpHandler handler(tools, [](const std::string&, const std::string&) {});
    const HttpRequest request{19300, {{"MCP-Protocol-Version", "2025-06-18"}},
                              R"({"jsonrpc":"2.0","id":1,"method":"tools/list"})"};
    const json list = json::parse(handler.Handle(request).body)["result"]["tools"];
    CHECK(list[0]["annotations"]["readOnlyHint"] == false && !list[0]["annotations"].contains("destructiveHint"));
    CHECK(list[1]["annotations"]["readOnlyHint"] == false && list[1]["annotations"]["destructiveHint"] == true);
}

}  // namespace

int main() {
    TestData data;
    SetConsoleOutputCP(CP_UTF8);
    TestResults();
    TestTools();
    return Failures();
}
