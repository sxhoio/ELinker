// MCP 协议层：版本、请求头校验、工具调用和各种不合规的请求。
#include "mcp.h"

#include "check.h"

#include <psapi.h>

using nlohmann::json;

namespace {

constexpr char kModern[] = "2026-07-28";

std::string g_client;  // 最近一次报出的客户端

McpHandler MakeHandler() {
    return McpHandler({
        {"echo_port", "端口", "返回端口", [](int port, const json&) { return json{{"port", port}}; }},
        {"busy", "忙", "总是失败", [](int, const json&) -> json { throw ToolError("正在忙"); }},
        {"broken", "坏的", "抛出内部异常", [](int, const json&) -> json { throw std::runtime_error("secret detail"); }},
        {"echo", "参数", "原样返回参数", [](int, const json& arguments) { return arguments; },
         {{"type", "object"},
          {"properties",
           {{"words", {{"type", "array"}, {"items", {{"type", "string"}}}, {"minItems", 1}, {"maxItems", 2}}},
            {"count", {{"type", "integer"}, {"minimum", 1}, {"maximum", 9}}},
            {"mode", {{"type", "string"}, {"enum", {"x", "y"}}}},
            {"pair", {{"type", "object"}, {"properties", {{"a", {{"type", "string"}}}}}, {"required", {"a"}}}},
            {"on", {{"type", "boolean"}}}}},
          {"required", {"words"}}}, false},
        {"half", "部分失败", "失败时也有结构化内容",
         [](int, const json&) -> json { throw ToolError("没成功", {{"ok", false}}); }},
    }, [](const std::string& name, const std::string& version) { g_client = name + "/" + version; });
}

json Meta(const char* version) {
    return {{"io.modelcontextprotocol/protocolVersion", version},
            {"io.modelcontextprotocol/clientInfo", {{"name", "test"}, {"version", "1"}}},
            {"io.modelcontextprotocol/clientCapabilities", json::object()}};
}

constexpr size_t kMaxBody = 16 * 1024 * 1024;

// 执行 work 期间，进程专用内存的峰值比原来的峰值高出多少 MiB。
template <class Work>
double PeakMemoryGrowth(Work work) {
    const auto peak = [] {
        PROCESS_MEMORY_COUNTERS counters;
        GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof(counters));
        return counters.PeakPagefileUsage;
    };
    const SIZE_T before = peak();
    work();
    return static_cast<double>(peak() - before) / 1024 / 1024;
}

struct Result {
    int status;
    json body;
    int Error() const { return body.contains("error") ? body["error"]["code"].get<int>() : 0; }
};

Result Send(McpHandler& handler, const std::string& body, std::vector<std::pair<std::string, std::string>> headers) {
    const HttpResponse response = handler.Handle({19300, std::move(headers), body});
    return {response.status, response.body.empty() ? json() : json::parse(response.body)};
}

Result Modern(McpHandler& handler, const std::string& method, json params = json::object()) {
    params["_meta"] = Meta(kModern);
    std::vector<std::pair<std::string, std::string>> headers = {{"mcp-protocol-version", kModern}, {"mcp-method", method}};
    if (params.contains("name")) {
        headers.emplace_back("mcp-name", params["name"].get<std::string>());
    }
    return Send(handler, json{{"jsonrpc", "2.0"}, {"id", "a"}, {"method", method}, {"params", params}}.dump(), headers);
}

Result Legacy(McpHandler& handler, const std::string& method, const json& params, const char* version = "2025-11-25") {
    return Send(handler, json{{"jsonrpc", "2.0"}, {"id", 7}, {"method", method}, {"params", params}}.dump(),
                {{"MCP-Protocol-Version", version}});
}

void TestModern() {
    McpHandler handler = MakeHandler();

    const Result discover = Modern(handler, "server/discover");
    CHECK(discover.status == 200 && discover.body["id"] == "a");
    CHECK(g_client == "test/1");
    CHECK(discover.body["result"]["supportedVersions"] == json::array({"2026-07-28", "2025-11-25", "2025-06-18"}));
    CHECK(discover.body["result"]["capabilities"]["tools"].is_object());
    CHECK(discover.body["result"]["ttlMs"].is_number_unsigned() && discover.body["result"].contains("cacheScope"));

    const Result list = Modern(handler, "tools/list");
    CHECK(list.body["result"]["resultType"] == "complete" && list.body["result"].contains("ttlMs"));
    CHECK(list.body["result"]["_meta"]["io.modelcontextprotocol/serverInfo"]["name"] == "ELinker");
    const json& tool = list.body["result"]["tools"][0];
    CHECK(list.body["result"]["tools"].size() == 5 && tool["name"] == "echo_port");
    CHECK(list.body["result"]["tools"][3]["annotations"]["readOnlyHint"] == false);
    CHECK(tool["annotations"]["readOnlyHint"] == true && tool["inputSchema"]["type"] == "object");

    const Result call = Modern(handler, "tools/call", {{"name", "echo_port"}});
    CHECK(call.body["result"]["structuredContent"]["port"] == 19300 && call.body["result"]["isError"] == false);
    CHECK(json::parse(call.body["result"]["content"][0]["text"].get<std::string>())["port"] == 19300);

    CHECK(Modern(handler, "ping").status == 404 && Modern(handler, "ping").Error() == -32601);
    CHECK(Modern(handler, "initialize").status == 404);
}

void TestModernValidation() {
    McpHandler handler = MakeHandler();
    json request = {{"jsonrpc", "2.0"}, {"id", 1}, {"method", "tools/call"},
                    {"params", {{"name", "echo_port"}, {"_meta", Meta(kModern)}}}};
    const auto send = [&](std::vector<std::pair<std::string, std::string>> headers) {
        return Send(handler, request.dump(), std::move(headers));
    };
    const std::pair<std::string, std::string> version = {"MCP-Protocol-Version", kModern};
    const std::pair<std::string, std::string> method = {"Mcp-Method", "tools/call"};

    CHECK(send({version, method, {"Mcp-Name", "echo_port"}}).status == 200);
    CHECK(send({version, method, {"Mcp-Name", "=?base64?ZWNob19wb3J0?="}}).status == 200);
    CHECK(send({version, method, {"Mcp-Name", "=?base64?AAAA?="}}).Error() == -32020);
    CHECK(send({version, method}).Error() == -32020);
    CHECK(send({version, {"Mcp-Name", "echo_port"}}).Error() == -32020);
    CHECK(send({method, {"Mcp-Name", "echo_port"}}).Error() == -32020);  // 缺版本头
    CHECK(send({{"MCP-Protocol-Version", "2025-11-25"}, method}).Error() == -32020);
    CHECK(send({version, method}).status == 400);

    request["params"]["_meta"].erase("io.modelcontextprotocol/clientCapabilities");
    const Result missing = send({version, method, {"Mcp-Name", "echo_port"}});
    CHECK(missing.status == 400 && missing.Error() == -32602);

    request["params"]["_meta"] = Meta("2099-01-01");
    const Result unsupported = send({{"MCP-Protocol-Version", "2099-01-01"}, method});
    CHECK(unsupported.status == 400 && unsupported.Error() == -32022);
    CHECK(unsupported.body["error"]["data"]["requested"] == "2099-01-01");
    CHECK(unsupported.body["error"]["data"]["supported"][0] == kModern);
}

void TestLegacy() {
    McpHandler handler = MakeHandler();
    const auto initialize = [&](const char* version) {
        const json params = {{"protocolVersion", version}, {"capabilities", json::object()},
                             {"clientInfo", {{"name", "old"}, {"version", "1"}}}};
        return Send(handler, json{{"jsonrpc", "2.0"}, {"id", 0}, {"method", "initialize"}, {"params", params}}.dump(), {});
    };
    CHECK(initialize("2025-11-25").body["result"]["protocolVersion"] == "2025-11-25");
    CHECK(initialize("2025-06-18").body["result"]["protocolVersion"] == "2025-06-18");
    CHECK(initialize("2024-11-05").body["result"]["protocolVersion"] == "2025-11-25");
    CHECK(initialize("2025-11-25").body["result"]["serverInfo"]["version"] == "1.6.1");
    CHECK(initialize("2025-11-25").body["id"] == 0);
    CHECK(g_client == "old/1");

    const Result notification = Send(handler, R"({"jsonrpc":"2.0","method":"notifications/initialized"})",
                                     {{"MCP-Protocol-Version", "2025-11-25"}});
    CHECK(notification.status == 202 && notification.body.is_null());

    CHECK(Legacy(handler, "ping", json::object()).body["result"].empty());
    const Result list = Legacy(handler, "tools/list", json::object(), "2025-06-18");
    CHECK(list.body["result"]["tools"].size() == 5 && !list.body["result"].contains("resultType"));
    CHECK(list.body["result"]["tools"][3]["inputSchema"]["required"] == json::array({"words"}));
    CHECK(Legacy(handler, "tools/call", {{"name", "echo_port"}}).body["result"]["structuredContent"]["port"] == 19300);

    const Result unknown = Legacy(handler, "resources/list", json::object());
    CHECK(unknown.status == 200 && unknown.Error() == -32601);
    CHECK(Legacy(handler, "tools/list", json::object(), "2024-11-05").status == 400);
    CHECK(Send(handler, R"({"jsonrpc":"2.0","id":1,"method":"tools/list"})", {}).status == 400);
}

void TestToolErrors() {
    McpHandler handler = MakeHandler();
    const Result busy = Modern(handler, "tools/call", {{"name", "busy"}});
    CHECK(busy.status == 200 && busy.body["result"]["isError"] == true);
    CHECK(busy.body["result"]["content"][0]["text"] == "正在忙" && !busy.body["result"].contains("structuredContent"));

    const Result broken = Modern(handler, "tools/call", {{"name", "broken"}});
    CHECK(broken.body["result"]["isError"] == true);
    CHECK(broken.body.dump().find("secret detail") == std::string::npos);

    const json half = Modern(handler, "tools/call", {{"name", "half"}}).body["result"];
    CHECK(half["isError"] == true && half["structuredContent"]["ok"] == false);

    CHECK(Modern(handler, "tools/call", {{"name", "nothing"}}).Error() == -32602);
    CHECK(Modern(handler, "tools/call", {{"name", "echo_port"}, {"arguments", {1}}}).Error() == -32602);
    CHECK(Modern(handler, "tools/call", {{"name", "echo_port"}, {"arguments", {{"x", 1}}}}).body["result"]["isError"] == true);
    CHECK(Modern(handler, "tools/call", {{"name", "echo_port"}, {"arguments", json::object()}}).body["result"]["isError"] == false);
}

void TestArguments() {
    McpHandler handler = MakeHandler();
    // 参数正确时返回空，否则返回错误说明。
    const auto call = [&](const json& arguments) {
        const json result = Modern(handler, "tools/call", {{"name", "echo"}, {"arguments", arguments}}).body["result"];
        const std::string text = result["content"][0]["text"];
        CHECK(result["isError"] == true || result["structuredContent"] == arguments);
        return result["isError"] == true ? text.substr(0, text.find("。")) : std::string();
    };
    CHECK(call({{"words", {"甲"}}}).empty());
    CHECK(call({{"words", {"a", "b"}}, {"count", 9}, {"on", false}}).empty());
    CHECK(call(json::object()) == "缺少参数 words");
    CHECK(call({{"words", {"a"}}, {"word", 1}}) == "没有参数 word，可用的有：count、mode、on、pair、words");
    CHECK(call({{"words", "a"}}) == "参数 words 必须是数组");
    CHECK(call({{"words", json::array()}}) == "参数 words 必须有 1 到 2 项");
    CHECK(call({{"words", {"a", 1}}}) == "参数 words[1] 必须是字符串");
    CHECK(call({{"words", {"a"}}, {"count", 0}}) == "参数 count 必须在 1 到 9 之间");
    CHECK(call({{"words", {"a"}}, {"count", 1e30}}) == "参数 count 必须是整数");
    CHECK(call({{"words", {"a"}}, {"count", 18446744073709551615u}}) == "参数 count 必须在 1 到 9 之间");
    CHECK(call({{"words", {"a"}}, {"on", 1}}) == "参数 on 必须是 true 或 false");
    CHECK(call({{"words", {"a"}}, {"mode", "y"}, {"pair", {{"a", ""}}}}).empty());
    CHECK(call({{"words", {"a"}}, {"mode", "z"}}) == "参数 mode 只能是：x、y");
    CHECK(call({{"words", {"a"}}, {"pair", json::object()}}) == "缺少参数 pair.a");
    CHECK(call({{"words", {"a"}}, {"pair", {{"a", "1"}, {"b", 1}}}}) == "没有参数 pair.b，可用的有：a");
    CHECK(Modern(handler, "tools/call", {{"name", "echo"}}).body["result"]["isError"] == true);
}

void TestMalformed() {
    McpHandler handler = MakeHandler();
    const auto error = [&](const std::string& body) {
        const Result result = Send(handler, body, {{"MCP-Protocol-Version", kModern}});
        return result.status == 400 ? result.Error() : 0;
    };
    CHECK(error("") == -32700);
    CHECK(error("{\"jsonrpc\":") == -32700);
    CHECK(error("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"\xC4\xE3\"}") == -32700);  // GBK 字节，不是 UTF-8
    CHECK(error("[]") == -32600);
    CHECK(error("42") == -32600);
    CHECK(error(R"([{"jsonrpc":"2.0","id":1,"method":"tools/list"}])") == -32600);
    CHECK(error(R"({"jsonrpc":"1.0","id":1,"method":"tools/list"})") == -32600);
    CHECK(error(R"({"jsonrpc":"2.0","id":1})") == -32600);
    CHECK(error(R"({"jsonrpc":"2.0","id":null,"method":"tools/list"})") == -32600);
    CHECK(error(R"({"jsonrpc":"2.0","id":1.5,"method":"tools/list"})") == -32600);
    CHECK(error(R"({"jsonrpc":"2.0","id":1,"method":"tools/list","params":[]})") == -32602);

    // 嵌套最多 64 层，超出时立即拒绝，不会先为后面的内容分配内存。
    const auto nested = [](size_t levels) {  // 整个请求恰好有 levels 层
        return R"({"jsonrpc":"2.0","id":1,"method":"ping","params":{"x":)" + std::string(levels - 2, '[') +
               std::string(levels - 2, ']') + "}}";
    };
    CHECK(Send(handler, nested(64), {{"MCP-Protocol-Version", "2025-11-25"}}).status == 200);
    CHECK(error(nested(65)) == -32600);
    // 40 MiB 里有 32 MiB 是请求体本身：这里一份，处理时复制一份。
    CHECK(PeakMemoryGrowth([&] { CHECK(error(std::string(kMaxBody, '[')) == -32600); }) < 40);
    std::string objects;
    while (objects.size() < kMaxBody - 10) objects += R"({"a":)";
    CHECK(PeakMemoryGrowth([&] { CHECK(error(objects) == -32600); }) < 40);

    // 不嵌套但成员极多，一样会占用大量内存。
    std::string wide = "[";
    while (wide.size() < kMaxBody - 10) wide += "{},";
    CHECK(PeakMemoryGrowth([&] { CHECK(error(wide + "{}]") == -32600); }) < 40);

    // 字符串里的括号和逗号不算，大段文本照常接受。
    const std::string text = R"({"jsonrpc":"2.0","id":1,"method":"ping","params":{"x":"\\\"[{,)" +
                             std::string(1'000'000, '[') + std::string(1'000'000, ',') + R"("}})";
    CHECK(Send(handler, text, {{"MCP-Protocol-Version", "2025-11-25"}}).status == 200);
}

}  // namespace

void TestMcp() {
    TestModern();
    TestModernValidation();
    TestLegacy();
    TestToolErrors();
    TestArguments();
    TestMalformed();
}
