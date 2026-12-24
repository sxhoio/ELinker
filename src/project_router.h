#pragma once

#include <atomic>
#include <functional>
#include <vector>

#include "mcp.h"

// 同时打开了几个易语言时，一次工具调用由哪一个处理。约定见 docs/mcp-service.md 的“多开”。
// 找目标、列出全部 IDE 都不经过任何 IDE 的主线程，谁在编译、卡住都不影响。
class ProjectRouter {
public:
    struct Ports {
        int own = 0;
        int gateway = 0;  // 0 表示用不了网关端口
    };

    // cancelled 变成 true 以后，正在转发的请求立即放弃。
    ProjectRouter(std::function<Ports()> ports, const std::atomic<bool>& cancelled)
        : ports_(std::move(ports)), cancelled_(cancelled) {}

    // 给每个工具加上 project 参数。
    static std::vector<Tool> AddParameter(std::vector<Tool> tools);

    // 在这里执行，或者转给别的 IDE。从自己的端口进来的一律不转。用作 McpHandler 的 Dispatch。
    ToolOutcome Call(const HttpRequest& request, const Tool& tool, nlohmann::json arguments) const;

private:
    HttpResponse Forward(const HttpRequest& request, const Tool& tool, int port, const std::string& target) const;

    const std::function<Ports()> ports_;
    const std::atomic<bool>& cancelled_;
};
