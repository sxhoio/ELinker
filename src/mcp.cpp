#include "mcp.h"

#include <algorithm>
#include <array>
#include <optional>

#include "app_data.h"
#include "arguments.h"
#include "text.h"
#include "version.h"

using nlohmann::json;

namespace {

constexpr char kModernVersion[] = "2026-07-28";
constexpr std::array kLegacyVersions = {"2025-11-25", "2025-06-18"};

// 和 docs/ai-instructions.md 的内容一致，改的时候两处一起改。
constexpr char kInstructions[] = R"(ELinker 直接读写运行中的易语言 IDE，含未保存的修改。

【工具用法】
1. 先调 get_current_eide_info 核对 project_path，路径变了就停。开着多个易语言时，每次调用都带 project（照抄它列出的值，别只写进程号），不同工程可同时操作。
2. 定位 search_code，读函数 read_code_item（可多个），浏览 list_pages、read_page。
3. 改函数：edit_code_item（带 item_hash）。零散替换、插新函数：edit_page。整页重写用 write_page。增删页：add_page、delete_page。
4. 被拒时页面没改：按返回的新内容改，别用旧内容重试。“用户正在编辑”5 秒后试。“*** 被屏蔽的程序块 ***”开头的整块别改（“.' ”屏蔽的语句可以改）。没收到结果可能已改好，先重读。
5. 写入成功不代表语法对，用 compile 检查（不运行）；返回 running 就稍后只给 compile_id 再调。
6. edit_code_item 改声明名即改名，引用自动更新；只改名（含常量）用 rename_item。edit_page、write_page 不算。
7. 修改不自动保存。编译或核验通过，且用户明确要求保存时，才用 save_project。常量用 write_constants，图声用 add_resource；支持库不能改。“.程序集”行可改基类、公开（仅类）和备注，改名用 rename_item 或 edit_code_item。
8. 命令和类型别编，库和模块的用 search_commands 查。
9. 窗口用 read_form、edit_form（事件先 bind 再写代码）、add_form、delete_form。
10. 要通读全工程可用 export_project 导出成文本再读（改代码仍用上面的工具，改完重新导出）。

【写法】照读到的原文写。
声明行（逗号位置固定，尾空项可省）：
.程序集 名, 基类, 公开, 备注
.子程序 名, 返回类型, 公开, 备注
.参数 名, 类型, 参考 数组, 备注（属性也可为 可空）
.局部变量 名, 类型, 静态, "数组维数", 备注
.程序集变量 名, 类型, , "0", 备注
无返回值不公开：.子程序 处理, , , 备注
顺序：.子程序、.参数、.局部变量、空行、语句。子程序间空一行。

流程语句成对，缩进 4 空格，不用制表符：
.如果真 (甲 ＝ 1) … .如果真结束（没有否则）
.如果 (甲 ＞ 0) … .否则 … .如果结束
.判断开始 (甲 ＝ 1) … .判断 (甲 ＝ 2) … .默认 … .判断结束
判断每个分支写全条件。
.计次循环首 (次数, i) … .计次循环尾 ()
.变量循环首 (1, 10, 1, i) … .变量循环尾 ()
.判断循环首 (i ＜ 10) … .判断循环尾 ()
.循环判断首 () … .循环判断尾 (i ＜ 10)
跳出、继续：跳出循环 ()、到循环尾 ()

赋值用全角：和 ＝ 甲 ＋ 乙
运算符：＋ － × ÷ ＝ ≠ ＜ ＞ ≤ ≥ 且 或。不要写 ==、!=、&&、||、+=。
文本用中文引号：名称 ＝ “张三”
换行无 \n 转义：内容 ＝ “第一行” ＋ #换行符 ＋ “第二行”
注释用半角单引号：' 说明
“.' ”开头的语句被屏蔽，按行算：只屏蔽“判断开始”，其余分支和“.默认”仍编译；停用整段要逐行屏蔽，但“.否则”“.默认”“.如果结束”“.如果真结束”“.判断结束”照原样写，不加“'”。
取反写 完成 ＝ 假，不写 !
数组下标从 1 起：首项 ＝ 数组 [1]
动态数组维数 "0"：.局部变量 列表, 整数型, , "0"
加成员、取个数：加入成员 (列表, 5)、取数组成员数 (列表)
返回：返回 (和)，无返回值写 返回 ()
调用总带括号，括号前留空格：对象.方法1 ()
省略参数留逗号：标准输出 (, “内容”)
常量前加 #：值 ＝ #常量2
只能用 GBK 字符。)";

// JSON-RPC 错误码；-32020 起的几个由 MCP 规范定义。
constexpr int kParseError = -32700;
constexpr int kInvalidRequest = -32600;
constexpr int kMethodNotFound = -32601;
constexpr int kInvalidParams = -32602;
constexpr int kHeaderMismatch = -32020;
constexpr int kUnsupportedVersion = -32022;

// 正常的请求只有几层、几十个成员。上限防的是特殊构造的内容：解析后可能占用上千 MiB，
// 而 IDE 是 32 位进程，最多只有 2 GiB。大段文本是一个成员，不受影响。
constexpr int kMaxJsonDepth = 64;
constexpr int kMaxJsonItems = 100'000;

struct RpcError {
    int http_status;
    int code;
    std::string message;
    json data = nullptr;
};

bool IsLegacyVersion(const std::string& version) {
    return std::ranges::find(kLegacyVersions, version) != kLegacyVersions.end();
}

json SupportedVersions() {
    json versions = json::array({kModernVersion});
    versions.insert(versions.end(), {kLegacyVersions[0], kLegacyVersions[1]});
    return versions;
}

json ServerInfo() {
    return JsonObject({{"name", "ELinker"}, {"version", kVersion}});
}

json Capabilities() {
    return JsonObject({{"tools", json::object()}});
}

// 取对象里的字符串成员；没有或类型不对时返回空。
std::optional<std::string> StringMember(const json& object, const char* key) {
    const auto found = object.is_object() ? object.find(key) : object.end();
    return found != object.end() && found->is_string() ? std::optional(found->get<std::string>()) : std::nullopt;
}

const json& Member(const json& object, const char* key) {
    static const json kNull;
    const auto found = object.is_object() ? object.find(key) : object.end();
    return found != object.end() ? *found : kNull;
}

json TextContent(const std::string& text) {
    return json::array({JsonObject({{"type", "text"}, {"text", text}})});
}

// 解析之前先数一遍括号和逗号，不管内容是否合法，也不分配内存。
// 不用 nlohmann 的解析回调来检查：带回调时，每个对象结束都要扫一遍前面的兄弟，成员一多就慢得像卡死。
bool IsTooComplex(const std::string& body) {
    int depth = 0;
    int items = 0;
    bool in_string = false;
    for (size_t i = 0; i < body.size(); ++i) {
        const char c = body[i];
        if (in_string) {
            if (c == '\\') {
                ++i;  // 跳过被转义的字符，它可能是引号
            } else if (c == '"') {
                in_string = false;
            }
        } else if (c == '"') {
            in_string = true;
        } else if (c == '[' || c == '{') {
            ++items;
            ++depth;
        } else if (c == ']' || c == '}') {
            --depth;
        } else if (c == ',') {
            ++items;
        }
        if (depth > kMaxJsonDepth || items > kMaxJsonItems) {
            return true;
        }
    }
    return false;
}

// Mcp-Name 里不能直接写进请求头的名字用 =?base64?...?= 包起来。
// 我们的工具名都是 ASCII，客户端没有理由编码，但规范要求比较前先解码。
std::string DecodeHeaderValue(const std::string& value) {
    constexpr std::string_view kPrefix = "=?base64?";
    constexpr std::string_view kSuffix = "?=";
    if (!value.starts_with(kPrefix) || !value.ends_with(kSuffix) || value.size() < kPrefix.size() + kSuffix.size()) {
        return value;
    }
    constexpr std::string_view kAlphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string result;
    unsigned bits = 0;
    int bit_count = 0;
    for (const char c : value.substr(kPrefix.size(), value.size() - kPrefix.size() - kSuffix.size())) {
        const size_t digit = kAlphabet.find(c);
        if (digit == std::string_view::npos) {
            break;  // 结尾的 =，或者非法字符；后一种情况结果自然对不上
        }
        bits = bits << 6 | static_cast<unsigned>(digit);
        bit_count += 6;
        if (bit_count >= 8) {
            bit_count -= 8;
            result += static_cast<char>(bits >> bit_count & 0xFF);
        }
    }
    return result;
}

}  // namespace

// 请求里用得到的部分。
struct McpHandler::Message {
    json id;  // 字符串或整数；通知为 null
    std::string method;
    std::optional<std::string> meta_version;  // _meta 里的协议版本
    bool has_client_capabilities = false;
    std::string client_name;  // 客户端没有报出时为空
    std::string client_version;
    std::optional<std::string> initialize_version;  // initialize 的 protocolVersion
    std::string tool_name;
    json arguments;  // tools/call 的参数，没有给出时为 null
};

McpHandler::McpHandler(std::vector<Tool> tools, ClientCallback on_client, Dispatch dispatch)
    : tools_(std::move(tools)), on_client_(std::move(on_client)), dispatch_(std::move(dispatch)) {}

ToolOutcome McpHandler::CallDirectly(const HttpRequest& request, const Tool& tool, json arguments) {
    return tool.call(request.port, arguments);
}

HttpResponse McpHandler::Handle(const HttpRequest& request) {
    json id;
    try {
        const Message message = Parse(request.body);
        if (message.id.is_null()) {
            return {202, ""};  // 通知，没有需要处理的
        }
        id = message.id;

        const auto header_version = request.Header("MCP-Protocol-Version");
        if (message.method == "initialize" && !header_version && !message.meta_version) {
            return HandleLegacy(request, message);
        }
        if (!header_version) {
            throw RpcError{400, kHeaderMismatch, "缺少请求头 MCP-Protocol-Version"};
        }
        if (message.meta_version && *message.meta_version != *header_version) {
            throw RpcError{400, kHeaderMismatch, "请求头 MCP-Protocol-Version 和 _meta 里的协议版本不一致"};
        }
        if (*header_version == kModernVersion) {
            return HandleModern(request, message);
        }
        if (IsLegacyVersion(*header_version)) {
            return HandleLegacy(request, message);
        }
        throw RpcError{400, kUnsupportedVersion, "不支持这个协议版本",
                       JsonObject({{"supported", SupportedVersions()}, {"requested", *header_version}})};
    } catch (const RpcError& error) {
        json body = JsonObject({{"jsonrpc", "2.0"}, {"error", JsonObject({{"code", error.code}, {"message", error.message}})}});
        if (!id.is_null()) {
            body["id"] = id;
        }
        if (!error.data.is_null()) {
            body["error"]["data"] = error.data;
        }
        return {error.http_status, body.dump()};
    }
}

McpHandler::Message McpHandler::Parse(const std::string& body) const {
    if (IsTooComplex(body)) {
        throw RpcError{400, kInvalidRequest, "JSON 太复杂：最多嵌套 64 层，最多 10 万个成员"};
    }
    json root = ParseJson(body);
    if (root.is_discarded()) {
        throw RpcError{400, kParseError, "不是合法的 JSON"};
    }
    Message message;
    const auto method = StringMember(root, "method");
    if (StringMember(root, "jsonrpc") != "2.0" || !method) {
        throw RpcError{400, kInvalidRequest, "不是合法的 JSON-RPC 2.0 请求（不支持批量请求）"};
    }
    message.method = *method;
    if (root.contains("id")) {
        message.id = root["id"];
        if (!message.id.is_string() && !message.id.is_number_integer()) {
            throw RpcError{400, kInvalidRequest, "id 必须是字符串或整数"};
        }
    }

    const json& params = Member(root, "params");
    const json& meta = Member(params, "_meta");
    message.meta_version = StringMember(meta, "io.modelcontextprotocol/protocolVersion");
    message.has_client_capabilities = Member(meta, "io.modelcontextprotocol/clientCapabilities").is_object();
    message.initialize_version = StringMember(params, "protocolVersion");
    const json& client = message.method == "initialize" ? Member(params, "clientInfo")
                                                        : Member(meta, "io.modelcontextprotocol/clientInfo");
    // title 是给人看的名字，有就用它。
    message.client_name = StringMember(client, "title").value_or(StringMember(client, "name").value_or("")).substr(0, 100);
    message.client_version = StringMember(client, "version").value_or("").substr(0, 100);
    message.tool_name = StringMember(params, "name").value_or("");
    if (params.is_object() && params.contains("arguments")) {
        message.arguments = std::move(root["params"]["arguments"]);
    }
    return message;
}

HttpResponse McpHandler::HandleModern(const HttpRequest& request, const Message& message) {
    if (!message.meta_version || !message.has_client_capabilities) {
        throw RpcError{400, kInvalidParams, "_meta 里缺少协议版本或 clientCapabilities"};
    }
    if (request.Header("Mcp-Method") != message.method) {
        throw RpcError{400, kHeaderMismatch, "请求头 Mcp-Method 缺失或和请求内容不一致"};
    }
    if (message.method == "tools/call" &&
        DecodeHeaderValue(request.Header("Mcp-Name").value_or("")) != message.tool_name) {
        throw RpcError{400, kHeaderMismatch, "请求头 Mcp-Name 缺失或和请求内容不一致"};
    }
    if (!message.client_name.empty()) {
        on_client_(message.client_name, message.client_version);
    }

    json result;
    if (message.method == "server/discover") {
        result = JsonObject({{"supportedVersions", SupportedVersions()},
                  {"capabilities", Capabilities()},
                  {"instructions", kInstructions}});
    } else if (message.method == "tools/list") {
        result = ListTools();
    } else if (message.method == "tools/call") {
        ToolOutcome outcome = CallTool(request, message);
        if (auto* const response = std::get_if<HttpResponse>(&outcome)) {
            return std::move(*response);
        }
        result = std::move(*std::get_if<json>(&outcome));
    } else {
        throw RpcError{404, kMethodNotFound, "没有这个方法：" + message.method};
    }
    if (message.method != "tools/call") {
        result["ttlMs"] = 60 * 1000;
        result["cacheScope"] = "private";
    }
    result["resultType"] = "complete";
    result["_meta"] = JsonObject({{"io.modelcontextprotocol/serverInfo", ServerInfo()}});
    return {200, JsonObject({{"jsonrpc", "2.0"}, {"id", message.id}, {"result", result}}).dump()};
}

HttpResponse McpHandler::HandleLegacy(const HttpRequest& request, const Message& message) {
    json result;
    if (message.method == "initialize") {
        if (!message.initialize_version) {
            throw RpcError{200, kInvalidParams, "缺少 protocolVersion"};
        }
        if (!message.client_name.empty()) {
            on_client_(message.client_name, message.client_version);
        }
        // 客户端要的版本不支持时，按规范返回我们支持的最新版本，由客户端决定是否继续。
        result = JsonObject({{"protocolVersion",
                   IsLegacyVersion(*message.initialize_version) ? *message.initialize_version : kLegacyVersions[0]},
                  {"capabilities", Capabilities()},
                  {"serverInfo", ServerInfo()},
                  {"instructions", kInstructions}});
    } else if (message.method == "ping") {
        result = json::object();
    } else if (message.method == "tools/list") {
        result = ListTools();
    } else if (message.method == "tools/call") {
        ToolOutcome outcome = CallTool(request, message);
        if (auto* const response = std::get_if<HttpResponse>(&outcome)) {
            return std::move(*response);
        }
        result = std::move(*std::get_if<json>(&outcome));
    } else {
        // 旧版里 HTTP 404 表示会话失效，所以这里用 200。
        throw RpcError{200, kMethodNotFound, "没有这个方法：" + message.method};
    }
    return {200, JsonObject({{"jsonrpc", "2.0"}, {"id", message.id}, {"result", result}}).dump()};
}

json McpHandler::ListTools() const {
    json tools = json::array();
    for (const Tool& tool : tools_) {
        json annotations = JsonObject({{"readOnlyHint", tool.read_only}, {"openWorldHint", false}});
        if (tool.destructive) {
            annotations["destructiveHint"] = true;
        }
        tools.push_back(JsonObject({{"name", tool.name},
                         {"title", tool.title},
                         {"description", tool.description},
                         {"inputSchema", tool.input_schema},
                         {"annotations", std::move(annotations)}}));
    }
    return JsonObject({{"tools", tools}});
}

ToolOutcome McpHandler::CallTool(const HttpRequest& request, const Message& message) const {
    const auto tool = std::ranges::find(tools_, message.tool_name, &Tool::name);
    if (tool == tools_.end()) {
        throw RpcError{200, kInvalidParams, "没有这个工具：" + message.tool_name};
    }
    if (!message.arguments.is_null() && !message.arguments.is_object()) {
        throw RpcError{200, kInvalidParams, "arguments 必须是对象"};
    }

    std::string error;
    try {
        json arguments = message.arguments.is_null() ? json::object() : message.arguments;
        if (const std::string problem = CheckArguments(tool->input_schema, arguments); !problem.empty()) {
            throw ToolError(problem + "。请改正后重新调用。");
        }
        ToolOutcome outcome = dispatch_(request, *tool, std::move(arguments));
        if (std::holds_alternative<HttpResponse>(outcome)) {
            return outcome;
        }
        const json& content = *std::get_if<json>(&outcome);
        // 结构化内容之外再给一份文本，照顾只看文本的客户端。
        return JsonObject({{"content", TextContent(content.dump())},
                {"structuredContent", content},
                {"isError", false}});
    } catch (const ToolError& failure) {
        if (!failure.content.is_null()) {
            return JsonObject({{"content", TextContent(failure.content.dump())},
                    {"structuredContent", failure.content},
                    {"isError", true}});
        }
        error = failure.what();
    } catch (const std::exception& failure) {
        Log(L"工具 " + FromUtf8(message.tool_name) + L" 出错：" + FromUtf8(failure.what()));
        error = "ELinker 内部出错，重试多半没有用。请让用户查看日志 %LOCALAPPDATA%\\ELinker\\logs\\ELinker.log。";
    }
    return JsonObject({{"content", TextContent(error)}, {"isError", true}});
}
