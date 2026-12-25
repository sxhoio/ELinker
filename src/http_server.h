#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

struct mg_connection;
struct mg_context;

struct HttpRequest {
    int port;  // 收到请求的监听端口，可能是共用端口，也可能是自己的
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;
    int remote_port = 0;  // 对方的端口

    // 按名字取请求头，不区分大小写。没有时返回空。
    std::optional<std::string> Header(std::string_view name) const;
};

struct HttpResponse {
    int status = 200;
    std::string body;  // JSON；为空表示没有正文
};

// 别的 IDE 转发请求时带上的头：原来那个连接的两个端口，“网关端口,AI 的端口”。
// 接到转发的 IDE 靠它在动手前确认 AI 还在等。
constexpr char kOriginHeader[] = "ELinker-Origin";

// 只监听 127.0.0.1 的 HTTP 服务，入口只有 POST /mcp。
// 安全检查（Host、Origin、内容类型、大小）在这里完成，通不过的请求不会交给处理函数。
class HttpServer {
public:
    // 会在多个工作线程里同时调用。
    using Handler = std::function<HttpResponse(const HttpRequest&)>;

    // 连续这么久收不到数据就放弃。本机的客户端总是一口气发完，停这么久说明卡住了。测试用短的。
    static constexpr std::chrono::milliseconds kRequestTimeout{5000};

    // should_yield 返回 true 或者工作线程都在忙时，共用端口上的连接先让给别的进程，20 毫秒后还没人接才自己接。
    // 它会在监听线程调用，要很快返回。
    explicit HttpServer(Handler handler, std::function<bool()> should_yield = [] { return false; },
                        std::chrono::milliseconds request_timeout = kRequestTimeout);
    // 停止监听，断开所有连接，并等工作线程全部退出。
    ~HttpServer();
    HttpServer(const HttpServer&) = delete;
    HttpServer& operator=(const HttpServer&) = delete;

    // 独占监听自己的端口，端口不可用时返回 false。成功之前可以换端口再试。
    bool Listen(int port);
    // 同时在一个和其他进程共用的监听套接字上等连接，必须是非阻塞的。Listen 成功以后才能调用，只能调用一次。
    // 套接字由本对象关闭，不影响其他进程手里的。
    void Share(std::uintptr_t socket);

private:
    static int OnRequest(mg_connection* connection);
    static int ShouldYield(const mg_context* context);
    HttpResponse Respond(mg_connection* connection) const;

    const Handler handler_;
    const std::function<bool()> should_yield_;
    const std::chrono::milliseconds request_timeout_;
    std::atomic<int> active_ = 0;  // 工作线程正在处理几个请求
    int port_ = 0;
    std::uintptr_t shared_ = 0;  // 共用的监听套接字，0 表示没有
    mg_context* context_ = nullptr;
};
