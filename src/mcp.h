#pragma once

#include <functional>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <string>
#include <vector>

#include "http_server.h"

// 工具执行失败。文字会原样交给 AI，要写清原因和下一步该怎么办。
struct ToolError : std::runtime_error {
    // content 是失败时也要返回的结构化内容，里面已经写明原因；没有就只返回文字。
    explicit ToolError(const std::string& message, nlohmann::json content = nullptr)
        : std::runtime_error(message), content(std::move(content)) {}
    nlohmann::json content;
};

struct Tool {
    std::string name;
    std::string title;
    std::string description;
    // 返回 JSON 对象。port 是收到请求的端口；arguments 已经按 input_schema 核对过，一定是对象。
    std::function<nlohmann::json(int port, const nlohmann::json& arguments)> call;
    // 参数的 JSON Schema，能用的关键字见 arguments.h。默认不带参数。
    nlohmann::json input_schema = {{"type", "object"},
                                   {"properties", nlohmann::json::object()},
                                   {"additionalProperties", false}};
    bool read_only = true;
    bool destructive = false;  // 会删掉内容，客户端可以据此多问一句
};

// MCP 协议层，只有工具功能。同时支持两类客户端：
// - 2026-07-28：无握手，每个请求自带版本；
// - 2025-11-25、2025-06-18：先 initialize，之后每个请求带版本头。
// 不使用会话，每个请求独立处理。
class McpHandler {
public:
    // 客户端报出名称和版本时调用。旧版客户端只在握手时报，新版每个请求都报。
    using ClientCallback = std::function<void(const std::string& name, const std::string& version)>;

    McpHandler(std::vector<Tool> tools, ClientCallback on_client);

    // 处理一次 POST。可以在多个线程同时调用。
    HttpResponse Handle(const HttpRequest& request);

private:
    struct Message;

    Message Parse(const std::string& body) const;
    HttpResponse HandleModern(const HttpRequest& request, const Message& message);
    HttpResponse HandleLegacy(const HttpRequest& request, const Message& message);
    nlohmann::json ListTools() const;
    nlohmann::json CallTool(const Message& message, int port) const;

    const std::vector<Tool> tools_;
    const ClientCallback on_client_;
};
