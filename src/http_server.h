#pragma once

#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

struct mg_connection;
struct mg_context;

struct HttpRequest {
    int port;  // 收到请求的监听端口
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;

    // 按名字取请求头，不区分大小写。没有时返回空。
    std::optional<std::string> Header(std::string_view name) const;
};

struct HttpResponse {
    int status = 200;
    std::string body;  // JSON；为空表示没有正文
};

// 只监听 127.0.0.1 的 HTTP 服务，只有 POST /mcp 一个入口。
// 安全检查（Host、Origin、内容类型、大小）在这里完成，通不过的请求不会交给处理函数。
class HttpServer {
public:
    // 会在多个工作线程里同时调用。
    using Handler = std::function<HttpResponse(const HttpRequest&)>;

    explicit HttpServer(Handler handler);
    // 停止监听，断开所有连接，并等工作线程全部退出。
    ~HttpServer();
    HttpServer(const HttpServer&) = delete;
    HttpServer& operator=(const HttpServer&) = delete;

    // 独占监听一个端口，端口不可用时返回 false。成功之前可以换端口再试。
    bool Listen(int port);

private:
    static int OnRequest(mg_connection* connection);
    HttpResponse Respond(mg_connection* connection) const;

    const Handler handler_;
    int port_ = 0;
    mg_context* context_ = nullptr;
};
