#include "mcp_service.h"

#include "app_data.h"
#include "main_thread.h"
#include "text.h"

using State = ServiceStatus::State;

// 成员按声明的相反顺序销毁：先停 HTTP 线程，再释放它们用到的东西。
struct McpService::Running {
    explicit Running(McpService& service)
        : main_thread(service.ide_window_, service.main_thread_timeout_),
          mcp(service.make_tools_(main_thread),
              [&service](const std::string& name, const std::string& version) { service.OnClient(name, version); }),
          http([this](const HttpRequest& request) { return mcp.Handle(request); }) {}

    // HTTP 线程可能正在等主线程，而这里就在主线程上，必须先让它们放弃等待。
    ~Running() { main_thread.Stop(); }

    MainThread main_thread;
    McpHandler mcp;
    HttpServer http;
};

McpService::McpService(HWND ide_window, Background& background, MakeToolsFunction make_tools,
                       std::chrono::milliseconds main_thread_timeout)
    : ide_window_(ide_window),
      background_(background),
      make_tools_(std::move(make_tools)),
      main_thread_timeout_(main_thread_timeout) {}

McpService::~McpService() {
    Stop();
}

void McpService::Start() {
    if (running_) {
        running_->main_thread.AfterJob(nullptr);
        return;
    }
    running_ = std::make_unique<Running>(*this);  // 里面的窗口必须由主线程创建
    SetStatus(State::kStarting, Status().port);
    background_.Post([this] { Listen(); });
}

void McpService::Listen() {
    // 直接监听，以成败为准。先检查再监听的话，两个 IDE 同时启动可能选中同一个端口。
    const int last_port = Status().port;
    int port = last_port != 0 && running_->http.Listen(last_port) ? last_port : 0;
    for (int candidate = kFirstPort; port == 0 && candidate <= kLastPort; ++candidate) {
        if (running_->http.Listen(candidate)) {
            port = candidate;
        }
    }
    if (port == 0) {
        SetStatus(State::kNoPort, last_port);
        Log(L"MCP 服务没有启动：端口 " + std::to_wstring(kFirstPort) + L" 到 " + std::to_wstring(kLastPort) + L" 都被占用");
    } else {
        SetStatus(State::kRunning, port);
        Log(L"MCP 服务已启动：http://127.0.0.1:" + std::to_wstring(port) + L"/mcp");
    }
}

void McpService::Stop() {
    if (!running_) {
        return;
    }
    if (busy()) {
        running_->main_thread.AfterJob([this] { Stop(); });
        return;
    }
    background_.Wait();  // 可能还在选端口
    running_.reset();
    SetStatus(State::kStopped, Status().port);
    background_.Post([] { Log(L"MCP 服务已停止"); });
}

bool McpService::busy() const {
    return running_ && running_->main_thread.running();
}

ServiceStatus McpService::Status() const {
    const std::lock_guard lock(mutex_);
    return status_;
}

void McpService::Observe(HWND window, UINT message) {
    const std::lock_guard lock(mutex_);
    observer_ = window;
    observer_message_ = message;
}

void McpService::SetStatus(State state, int port) {
    const std::lock_guard lock(mutex_);
    status_.state = state;
    status_.port = port;
    Notify();
}

void McpService::OnClient(const std::string& name, const std::string& version) {
    bool is_new;
    {
        const std::lock_guard lock(mutex_);
        is_new = name != status_.client;
        status_.client = name;
        GetLocalTime(&status_.client_time);
        Notify();
    }
    if (is_new) {  // 写日志可能很慢，不能占着锁，主线程也要用它
        Log(L"AI 工具已连接：" + FromUtf8(name + " " + version));
    }
}

void McpService::Notify() const {
    if (observer_) {
        PostMessageW(observer_, observer_message_, 0, 0);
    }
}
