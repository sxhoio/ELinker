#pragma once

#include <windows.h>

#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "background.h"
#include "mcp.h"

class MainThread;

struct ServiceStatus {
    enum class State { kStopped, kStarting, kRunning, kNoPort };  // kNoPort：所有端口都被占用

    State state = State::kStopped;
    int port = 0;             // 最近一次成功监听的端口，0 表示还没有过
    std::string client;       // 最近连接的 AI 工具，空表示还没有
    SYSTEMTIME client_time{};  // 最近连接的本地时间
};

// 整个 MCP 服务：选端口、监听、停止。除 Status 外都必须在 IDE 主线程调用。
class McpService {
public:
    static constexpr int kFirstPort = 19300;
    static constexpr int kLastPort = 19319;

    using MakeToolsFunction = std::function<std::vector<Tool>(MainThread&)>;

    McpService(HWND ide_window, Background& background, MakeToolsFunction make_tools,
               std::chrono::milliseconds main_thread_timeout = std::chrono::seconds(5));
    ~McpService();

    // 开始监听，立即返回，结果看 Status。优先用上次的端口，不行再从 19300 开始逐个试。
    void Start();
    // 断开所有连接并停止监听。正在等主线程的请求会立即作废，不会死锁。
    // busy() 时改为等任务做完再停；期间又调用 Start 就不停了。
    void Stop();
    // 是不是正在主线程上执行任务，例如编译。这时不能销毁本对象。
    bool busy() const;

    // 可以在任何线程调用。
    ServiceStatus Status() const;
    // 状态变化时向 window 投递 message；传 nullptr 取消。同一时间只有一个接收者。
    void Observe(HWND window, UINT message);

private:
    struct Running;

    void Listen();
    void SetStatus(ServiceStatus::State state, int port);
    void OnClient(const std::string& name, const std::string& version);
    void Notify() const;

    const HWND ide_window_;
    Background& background_;
    const MakeToolsFunction make_tools_;
    const std::chrono::milliseconds main_thread_timeout_;
    std::unique_ptr<Running> running_;

    mutable std::mutex mutex_;  // 保护以下成员
    ServiceStatus status_;
    HWND observer_ = nullptr;
    UINT observer_message_ = 0;
};
