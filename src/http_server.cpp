#include "http_server.h"

#include <civetweb.h>
#include <windows.h>

#include <algorithm>
#include <cstring>
#include <nlohmann/json.hpp>

#include "app_data.h"
#include "text.h"

namespace {

constexpr long long kMaxBodySize = 16 * 1024 * 1024;

bool EqualsIgnoreCase(std::string_view a, std::string_view b) {
    return a.size() == b.size() && _strnicmp(a.data(), b.data(), a.size()) == 0;
}

// 没有进入 JSON-RPC 处理的请求也返回 JSON-RPC 错误，按规范不带 id。
HttpResponse Reject(int status, const char* message) {
    const nlohmann::json body = {{"jsonrpc", "2.0"}, {"error", {{"code", -32600}, {"message", message}}}};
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

int OnLog(const mg_connection*, const char* message) {
    Log(L"HTTP：" + FromUtf8(message));
    return 1;
}

}  // namespace

std::optional<std::string> HttpRequest::Header(std::string_view name) const {
    const auto found = std::ranges::find_if(headers, [&](const auto& item) { return EqualsIgnoreCase(item.first, name); });
    return found == headers.end() ? std::nullopt : std::optional(found->second);
}

HttpServer::HttpServer(Handler handler) : handler_(std::move(handler)) {
    mg_init_library(0);
}

HttpServer::~HttpServer() {
    mg_stop(context_);
    mg_exit_library();
}

bool HttpServer::Listen(int port) {
    port_ = port;  // 监听一成功就可能收到请求，所以要先记下来
    const std::string address = "127.0.0.1:" + std::to_string(port);
    const char* options[] = {
        "listening_ports", address.c_str(),  // CivetWeb 在 Windows 上固定使用 SO_EXCLUSIVEADDRUSE
        "num_threads", "2",  // 工作线程按需创建，之后不会退出；加上监听线程共 3 个
        // 连续这么久收不到数据就放弃。本机的客户端总是一口气发完，停这么久说明卡住了。
        "request_timeout_ms", "5000",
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

int HttpServer::OnRequest(mg_connection* connection) {
    // 每个连接只处理一个请求。不说明的话，CivetWeb 会为了复用连接去读完剩下的内容，
    // 对方卡住时又要多等一个超时。
    mg_disable_connection_keep_alive(connection);
    const auto* server = static_cast<const HttpServer*>(mg_get_user_data(mg_get_context(connection)));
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
    HttpRequest request{port_, {}, {}};
    for (int i = 0; i < info->num_headers; ++i) {
        request.headers.emplace_back(info->http_headers[i].name, info->http_headers[i].value);
    }

    // 防止网页借浏览器访问本机服务：DNS 重绑定时 Host 不对，跨站请求会带 Origin。
    const auto host_count = std::ranges::count_if(
        request.headers, [](const auto& item) { return EqualsIgnoreCase(item.first, "Host"); });
    const std::string host = request.Header("Host").value_or("");
    const std::string port = ":" + std::to_string(port_);
    if (host_count != 1 || (host != "127.0.0.1" + port && !EqualsIgnoreCase(host, "localhost" + port))) {
        return Reject(403, "Host 不对，只接受 127.0.0.1 和 localhost");
    }
    if (request.Header("Origin")) {
        return Reject(403, "不接受来自网页的请求");
    }

    if (!info->local_uri || std::strcmp(info->local_uri, "/mcp") != 0) {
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
    return handler_(request);
}
