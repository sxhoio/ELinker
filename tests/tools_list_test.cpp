// tools/list 返回的工具名、参数、标注，以及 initialize 返回的 instructions，和文档固定在一起。
// 用法：tools_list_test <docs 目录>
#include <windows.h>

#include <fstream>
#include <iterator>
#include <sstream>

#include "check.h"
#include "project_router.h"
#include "tools.h"

using nlohmann::json;

namespace {

// 参数按名称排序；必填的后面带 *；数组里对象的字段写在方括号里。
struct Expected {
    const char* name;
    const char* parameters;
    char kind;  // r 只读，w 会写，d 会写并且删内容
};

constexpr Expected kTools[] = {
    {"get_current_eide_info", "", 'r'},
    {"get_current_page_info", "", 'r'},
    {"list_pages", "filter", 'r'},
    {"search_code", "case_insensitive context limit offset page patterns* regex", 'r'},
    {"read_page", "line_count page* start_line", 'r'},
    {"read_code_item", "items*[name* occurrence page*]", 'r'},
    {"edit_code_item", "dry_run item_hash* lines[end* start* text*] name* occurrence page* text", 'w'},
    {"rename_item", "dry_run item_hash member name* new_name* page*", 'w'},
    {"edit_page", "dry_run edits*[new_text* old_text* replace_all] page*", 'w'},
    {"write_page", "base_hash* dry_run page* text*", 'w'},
    {"restore_page", "base_hash* page* snapshot_id", 'w'},
    {"add_page", "name* text type*", 'w'},
    {"delete_page", "base_hash* page*", 'd'},
    {"read_constants", "filter full", 'r'},
    {"write_constants", "items*[comment delete item_hash name* new_name public type value]", 'w'},
    {"list_resources", "type", 'r'},
    {"add_resource", "comment file_path* item_hash name* public type*", 'w'},
    {"export_resource", "file_path* name* type*", 'w'},
    {"delete_resource", "item_hash* name* type*", 'd'},
    {"list_modules", "", 'r'},
    {"add_module", "file_path*", 'w'},
    {"remove_module", "file_path name", 'd'},
    {"check_support_library", "name*", 'r'},
    {"read_form", "components depth detail form* limit offset", 'r'},
    {"edit_form", "dry_run edits* form* form_hash*", 'w'},
    {"add_form", "like name* text", 'w'},
    {"delete_form", "form* form_hash*", 'd'},
    {"save_project", "expected_project_path", 'w'},
    {"compile", "compile_id output_path static target", 'w'},
    {"debug", "action* cursor wait_seconds", 'w'},
    {"search_commands", "library limit query*", 'r'},
    {"export_project", "folder_path*", 'w'},
};

std::string Describe(const json& schema) {
    std::string text;
    const json required = schema.value("required", json::array());
    for (const auto& [name, property] : schema.at("properties").items()) {
        text += (text.empty() ? "" : " ") + name;
        for (const json& each : required) {
            if (each == name) text += "*";
        }
        if (property.contains("items") && property["items"].contains("properties")) {
            text += "[" + Describe(property["items"]) + "]";
        }
    }
    return text;
}

std::string ReadText(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    std::string text(std::istreambuf_iterator<char>(file), {});
    std::erase(text, '\r');
    return text;
}

// 文档里这个工具的那一行表格；没有就返回空。
std::string DocRow(const std::string& document, const std::string& name) {
    std::istringstream lines(document);
    for (std::string line; std::getline(lines, line);) {
        if (line.starts_with("| `" + name + "` |")) return line;
    }
    return {};
}

json Request(McpHandler& handler, const std::string& body) {
    const HttpRequest request{19300, {{"MCP-Protocol-Version", "2025-06-18"}}, body};
    return json::parse(handler.Handle(request).body).at("result");
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    const TestData data;
    SetConsoleOutputCP(CP_UTF8);
    if (argc != 2) {
        std::puts("usage: tools_list_test <docs>");
        return 2;
    }
    const std::filesystem::path docs = argv[1];
    const std::string service = ReadText(docs / "mcp-service.md");
    std::string instructions = ReadText(docs / "ai-instructions.md");
    while (instructions.ends_with('\n')) instructions.pop_back();

    MainThread main_thread(nullptr, std::chrono::milliseconds(100));
    McpHandler handler(ProjectRouter::AddParameter(MakeTools(main_thread)), [](const std::string&, const std::string&) {});

    const json initialized = Request(handler,
        R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-06-18","capabilities":{},"clientInfo":{"name":"test","version":"1"}}})");
    CHECK(!instructions.empty() && initialized.value("instructions", "") == instructions);

    const json tools = Request(handler, R"({"jsonrpc":"2.0","id":2,"method":"tools/list"})").at("tools");
    CHECK(tools.size() == std::size(kTools));
    for (std::size_t i = 0; i < tools.size() && i < std::size(kTools); ++i) {
        const json& tool = tools[i];
        const Expected& expected = kTools[i];
        const std::string name = tool.at("name");
        // project 是统一加上的，每个工具都有，都不是必填。文档里单独说明，不在每一行重复。
        json schema = tool.at("inputSchema");
        CHECK(schema.at("properties").erase("project") == 1);
        const std::string parameters = Describe(schema);
        const json& annotations = tool.at("annotations");
        const bool matches = name == expected.name && parameters == expected.parameters &&
                        annotations.at("readOnlyHint") == (expected.kind == 'r') &&
                        annotations.value("destructiveHint", false) == (expected.kind == 'd');
        if (!matches) std::printf("     %s: %s %s\n", name.c_str(), parameters.c_str(), annotations.dump().c_str());
        CHECK(matches);
        // 两个不带参数的信息工具在文档里是单独的小节，其余的在表格里，参数名要逐个写到。
        if (parameters.empty() && name != "list_modules") {
            CHECK(service.find("### `" + name + "`") != std::string::npos);
            continue;
        }
        const std::string row = DocRow(service, name);
        bool documented = !row.empty();
        std::istringstream words(parameters);
        for (std::string word; words >> word;) {
            // 去掉必填标记和嵌套的方括号，只留参数名。
            for (std::size_t begin = 0, end; begin < word.size(); begin = end + 1) {
                end = std::min(word.find_first_of("*[]", begin), word.size());
                const std::string part = word.substr(begin, end - begin);
                if (!part.empty() && row.find("`" + part + "`") == std::string::npos) {
                    std::printf("     %s: 文档里没有 %s\n", name.c_str(), part.c_str());
                    documented = false;
                }
            }
        }
        CHECK(documented);
    }
    return Failures();
}
