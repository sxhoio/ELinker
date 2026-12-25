#include "arguments.h"
#include "http_server.h"

#include <civetweb.h>
#include <winsock2.h>
#include <windows.h>
#include <iphlpapi.h>

#include <algorithm>
#include <cstring>
#include <nlohmann/json.hpp>

#include "app_data.h"
#include "main_thread.h"
#include "text.h"

#pragma comment(lib, "iphlpapi.lib")

namespace {

constexpr long long kMaxBodySize = 16 * 1024 * 1024;

// 工作线程最多几个。用到才创建，空闲 5 秒后只留 2 个，加上监听线程共 3 个（见 elinker.patch）。
constexpr int kMaxThreads = 16;
// 其中最多几个处理共用端口上的连接，满了就留在队列里，别的 IDE 可以接走。
// 只有这些请求会转发给别的 IDE、等别的 IDE 回答，所以剩下的线程总能处理别人转来的，几个 IDE 不会互相等死。
constexpr int kMaxSharedConnections = 10;

bool EqualsIgnoreCase(std::string_view a, std::string_view b) {
    return a.size() == b.size() && _strnicmp(a.data(), b.data(), a.size()) == 0;
}

// 没有进入 JSON-RPC 处理的请求也返回 JSON-RPC 错误，按规范不带 id。
HttpResponse Reject(int status, const char* message) {
    const nlohmann::json body = JsonObject({{"jsonrpc", "2.0"}, {"error", JsonObject({{"code", -32600}, {"message", message}})}});
    return {status, body.dump()};
}

// 读取请求体。超过上限返回空；对方中途不发了就返回已经收到的部分。
std::optional<std::string> ReadBody(mg_connection* connection, long long content_length) {
    std::string body;
    if (content_length > 0) {
        body.reserve(static_cast<size_t>(content_length));
    }
    char buffer[16 * 1024];
    while (true) {
        const int size = mg_read(connection, buffer, sizeof(buffer));
        if (size > 0) {
            if (static_cast<long long>(body.size()) + size > kMaxBodySize) {
                return std::nullopt;
            }
            body.append(buffer, static_cast<size_t>(size));
        }
        // mg_read 会尽量填满缓冲区，填不满说明已经读完，或者等到超时了。再读一次只会再等一个超时。
        if (size < static_cast<int>(sizeof(buffer))) {
            return body;
        }
    }
}

struct Connection {
    int local_port;
    int remote_port;
};

// 这些连接的对方是不是都还连着。CivetWeb 不给出套接字，只能查系统的连接表：对方一关闭，监听的那一端就不再是“已建立”。
// 表是全系统的，别的进程接到的连接也查得到。
// 只关闭发送方向的客户端也会被当成断开，但 HTTP 客户端都不这样做。查不到表时当作还连着。
bool AreConnected(const std::vector<Connection>& connections) {
    std::string table;
    ULONG size = 64 * 1024;
    DWORD error;
    do {
        table.resize(size);
        error = GetExtendedTcpTable(table.data(), &size, FALSE, AF_INET, TCP_TABLE_BASIC_CONNECTIONS, 0);
    } while (error == ERROR_INSUFFICIENT_BUFFER);
    if (error != NO_ERROR) {
        return true;
    }
    const auto* const rows = reinterpret_cast<const MIB_TCPTABLE*>(table.data());
    return std::ranges::all_of(connections, [&](const Connection& connection) {
        return std::any_of(rows->table, rows->table + rows->dwNumEntries, [&](const MIB_TCPROW& row) {
            return row.dwState == MIB_TCP_STATE_ESTAB &&
                   ntohs(static_cast<u_short>(row.dwLocalPort)) == connection.local_port &&
                   ntohs(static_cast<u_short>(row.dwRemotePort)) == connection.remote_port;
        });
    });
}

// 解析 kOriginHeader，格式不对时返回空。
std::optional<Connection> ParseOrigin(const std::string& text) {
    Connection origin{};
    int used = 0;
    if (sscanf_s(text.c_str(), "%5d,%5d%n", &origin.local_port, &origin.remote_port, &used) != 2 ||
        static_cast<std::size_t>(used) != text.size() || origin.local_port <= 0 || origin.remote_port <= 0) {
        return std::nullopt;
    }
    return origin;
}

int OnLog(const mg_connection*, const char* message) {
    Log(L"HTTP：" + FromUtf8(message));
    return 1;
}

}  // namespace

std::optional<std::string> HttpRequest::Header(std::string_view name) const {
    const auto found = std::ranges::find_if(headers, [&](const auto& item) { return EqualsIgnoreCase(item.first, name); });
    return found == headers.end() ? std::nullopt : std::optional(found->second);
}

HttpServer::HttpServer(Handler handler, std::function<bool()> should_yield, std::chrono::milliseconds request_timeout)
    : handler_(std::move(handler)), should_yield_(std::move(should_yield)), request_timeout_(request_timeout) {
    mg_init_library(0);
}

HttpServer::~HttpServer() {
    mg_stop(context_);
    if (shared_ != 0) {
        closesocket(shared_);  // 要等所有线程都退出：它们可能正在用它
    }
    mg_exit_library();
}

bool HttpServer::Listen(int port) {
    port_ = port;  // 监听一成功就可能收到请求，所以要先记下来
    const std::string address = "127.0.0.1:" + std::to_string(port);
    const std::string threads = std::to_string(kMaxThreads);
    const std::string timeout = std::to_string(request_timeout_.count());
    const char* options[] = {
        "listening_ports", address.c_str(),  // CivetWeb 在 Windows 上固定使用 SO_EXCLUSIVEADDRUSE
        "num_threads", threads.c_str(),
        "request_timeout_ms", timeout.c_str(),
        // 这几项默认是 *，会加到它自己生成的错误页上。我们不返回任何跨域头。
        "access_control_allow_origin", "",
        "access_control_allow_methods", "",
        "access_control_allow_headers", "",
        nullptr,
    };
    mg_callbacks callbacks{};
    callbacks.begin_request = OnRequest;
    callbacks.log_message = OnLog;
    context_ = mg_start(&callbacks, this, options);
    return context_ != nullptr;
}

void HttpServer::Share(std::uintptr_t socket) {
    shared_ = socket;
    mg_elinker_share(context_, socket, kMaxSharedConnections, ShouldYield);
}

int HttpServer::ShouldYield(const mg_context* context) {
    const auto* const server = static_cast<const HttpServer*>(mg_get_user_data(context));
    return server->active_ >= kMaxThreads || server->should_yield_();
}

int HttpServer::OnRequest(mg_connection* connection) {
    // 每个连接只处理一个请求。不说明的话，CivetWeb 会为了复用连接去读完剩下的内容，
    // 对方卡住时又要多等一个超时。
    mg_disable_connection_keep_alive(connection);
    auto* const server = static_cast<HttpServer*>(mg_get_user_data(mg_get_context(connection)));
    struct Active {
        explicit Active(std::atomic<int>& count) : count(count) { ++count; }
        ~Active() { --count; }
        std::atomic<int>& count;
    } const active(server->active_);
    HttpResponse response;
    try {
        response = server->Respond(connection);
    } catch (const std::exception& error) {
        Log(L"处理请求出错：" + FromUtf8(error.what()));
        response = {500, R"({"jsonrpc":"2.0","error":{"code":-32603,"message":"内部错误"}})"};
    }
    // 头和正文一次发出。分两次发的话，第二次可能要等对方的延迟确认，白白多出几十毫秒。
    std::string message = "HTTP/1.1 " + std::to_string(response.status) + " " +
                          mg_get_response_code_text(connection, response.status) +
                          "\r\nContent-Length: " + std::to_string(response.body.size()) +
                          "\r\nCache-Control: no-store\r\nConnection: close\r\n";
    if (!response.body.empty()) {
        message += "Content-Type: application/json\r\n";
    }
    if (response.status == 405) {
        message += "Allow: POST\r\n";
    }
    message += "\r\n" + response.body;
    mg_write(connection, message.data(), message.size());
    return response.status;
}

HttpResponse HttpServer::Respond(mg_connection* connection) const {
    const mg_request_info* info = mg_get_request_info(connection);
    HttpRequest request{info->server_port, {}, {}, info->remote_port};
    for (int i = 0; i < info->num_headers; ++i) {
        request.headers.emplace_back(info->http_headers[i].name, info->http_headers[i].value);
    }

    // 防止网页借浏览器访问本机服务：DNS 重绑定时 Host 不对，跨站请求会带 Origin。
    const auto host_count = std::ranges::count_if(
        request.headers, [](const auto& item) { return EqualsIgnoreCase(item.first, "Host"); });
    const std::string host = request.Header("Host").value_or("");
    const std::string port = ":" + std::to_string(info->server_port);
    if (host_count != 1 || (host != "127.0.0.1" + port && !EqualsIgnoreCase(host, "localhost" + port))) {
        return Reject(403, "Host 不对，只接受 127.0.0.1 和 localhost");
    }
    if (request.Header("Origin")) {
        return Reject(403, "不接受来自网页的请求");
    }

    const std::string_view uri = info->local_uri ? info->local_uri : "";
    if (uri != "/mcp") {
        return Reject(404, "没有这个地址，MCP 服务的地址是 /mcp");
    }
    if (std::strcmp(info->request_method, "POST") != 0) {
        return Reject(405, "只支持 POST");
    }
    std::string type = request.Header("Content-Type").value_or("");
    type.resize(std::min(type.find(';'), type.size()));
    type.resize(type.find_last_not_of(" \t") + 1);
    if (!EqualsIgnoreCase(type, "application/json")) {
        return Reject(415, "Content-Type 必须是 application/json");
    }

    if (info->content_length > kMaxBodySize) {
        return Reject(413, "请求超过 16 MiB");
    }
    if (EqualsIgnoreCase(request.Header("Expect").value_or(""), "100-continue")) {
        mg_printf(connection, "HTTP/1.1 100 Continue\r\n\r\n");
    }
    auto body = ReadBody(connection, info->content_length);
    if (!body) {
        return Reject(413, "请求超过 16 MiB");
    }
    if (info->content_length > static_cast<long long>(body->size())) {
        return Reject(400, "请求没有发完整");
    }
    request.body = std::move(*body);
    // 转来的请求有两个连接：转发的 IDE 和原来的 AI，断了哪个都没有人要结果了。
    // 我们只监听 127.0.0.1，这个头只可能来自本机；写错了只会让请求自己作废。
    std::vector<Connection> connections{{info->server_port, info->remote_port}};
    if (const auto origin = info->server_port == port_ ? ParseOrigin(request.Header(kOriginHeader).value_or("")) : std::nullopt) {
        connections.push_back(*origin);
    }
    const auto connected = [&] { return AreConnected(connections); };
    const RequestScope scope(connected);
    return handler_(request);
}
