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
#include "shared_port.h"

class MainThread;

struct ServiceStatus {
    enum class State { kStopped, kStarting, kRunning, kNoPort };  // kNoPort：自己的端口一个都监听不了

    State state = State::kStopped;
    // AI 工具该连的端口：平时是共用端口，还没加入或者用不了时是自己的端口。停止后保留，0 表示还没有过。
    int port = 0;
    int own_port = 0;  // 自己的端口，发到这里的请求一定由这个 IDE 处理。停止后保留，0 表示还没有过
    shared_port::Problem problem = shared_port::Problem::kNone;  // 为什么用不了共用端口
    std::string client;       // 最近连接的 AI 工具，空表示还没有
    SYSTEMTIME client_time{};  // 最近连接的本地时间
};

// 整个 MCP 服务：选端口、监听、停止。除 Status 外都必须在 IDE 主线程调用。
// 同时监听两个端口：和其他 IDE 共用的（AI 工具连它），以及自己的（见 instances.h）。
class McpService {
public:
    using MakeToolsFunction = std::function<std::vector<Tool>(MainThread&)>;

    // building 报告是不是正在编译：这时共用端口上的请求先让给别的 IDE。会在其他线程调用，不能等待。
    McpService(HWND ide_window, Background& background, MakeToolsFunction make_tools, std::function<bool()> building,
               std::chrono::milliseconds main_thread_timeout = std::chrono::seconds(5));
    ~McpService();

    // 开始监听，立即返回，结果看 Status。自己的端口优先用上次的，不行再逐个试。
    // 自己的端口一监听成功就算启动了，不等共用端口。用不了共用端口时，占着它的进程一退出，
    // 或者占着它的 IDE 一停止服务，就自动再试。
    void Start();
    // 断开自己的所有连接并停止监听，不影响其他 IDE。正在等主线程的请求会立即作废，不会死锁。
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

    void Listen();          // 在 background_ 上执行
    void JoinSharedPort();  // 在 Running::joining 上执行
    template <class Change>
    void ChangeStatus(Change change);
    void OnClient(const std::string& name, const std::string& version);
    void Notify() const;

    const HWND ide_window_;
    Background& background_;
    const MakeToolsFunction make_tools_;
    const std::function<bool()> building_;
    const std::chrono::milliseconds main_thread_timeout_;
    std::unique_ptr<Running> running_;

    mutable std::mutex mutex_;  // 保护以下成员
    ServiceStatus status_;
    HWND observer_ = nullptr;
    UINT observer_message_ = 0;
};
