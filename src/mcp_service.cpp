#include "mcp_service.h"

#include <atomic>

#include "app_data.h"
#include "http_server.h"
#include "instances.h"
#include "main_thread.h"
#include "project_router.h"
#include "text.h"

using instances::SharedPort;
using shared_port::Problem;
using State = ServiceStatus::State;

namespace {

const wchar_t* Describe(Problem problem) {
    switch (problem) {
        case Problem::kOccupied: return L"被旧版 ELinker 或别的程序占用";
        case Problem::kRefused: return L"由另一个易语言占用，没能和它共用，可能是两个易语言的权限不同";
        default: return L"";
    }
}

}  // namespace

// 成员按声明的相反顺序销毁：先停 HTTP 线程，再释放它们用到的东西。
struct McpService::Running {
    explicit Running(McpService& service)
        : main_thread(service.ide_window_, service.main_thread_timeout_),
          router(
              [&service] {
                  const ServiceStatus status = service.Status();
                  return ProjectRouter::Ports{status.own_port, status.port == SharedPort() ? status.port : 0};
              },
              stopping),
          mcp(
              ProjectRouter::AddParameter(service.make_tools_(main_thread)),
              [&service](const std::string& name, const std::string& version) { service.OnClient(name, version); },
              [this](const HttpRequest& request, const Tool& tool, nlohmann::json arguments) {
                  return router.Call(request, tool, std::move(arguments));
              }),
          http([this](const HttpRequest& request) { return mcp.Handle(request); }, service.building_),
          registration(service.ide_window_, [this, &service] { joining.Post([&service] { service.JoinSharedPort(); }); }) {}

    // HTTP 线程可能正在等主线程，而这里就在主线程上，必须先让它们放弃等待。
    ~Running() { main_thread.Stop(); }

    std::atomic<bool> stopping = false;
    MainThread main_thread;
    ProjectRouter router;
    McpHandler mcp;
    HttpServer http;
    instances::Registration registration;  // 先于 http 销毁：别的 IDE 先看不到自己，再断开连接
    shared_port::ExitWatch holder;         // 占着共用端口的进程
    shared_port::Cancellation leaving;     // 停止服务时不再等共用端口
    bool joined = false;                   // 只在 joining 上使用
    Background joining;  // 加入共用端口。可能要等几秒，不能占着 background_：关闭设置页、写设置都要等它
};

McpService::McpService(HWND ide_window, Background& background, MakeToolsFunction make_tools,
                       std::function<bool()> building, std::chrono::milliseconds main_thread_timeout)
    : ide_window_(ide_window),
      background_(background),
      make_tools_(std::move(make_tools)),
      building_(std::move(building)),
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
    ChangeStatus([](ServiceStatus& status) { status.state = State::kStarting; });
    background_.Post([this] { Listen(); });
}

void McpService::Listen() {
    // 直接监听，以成败为准。先检查再监听的话，两个 IDE 同时启动可能选中同一个端口。
    const int first = SharedPort() + 1, last = SharedPort() + instances::kPortCount - 1;
    const int last_port = Status().own_port;
    int port = last_port != 0 && running_->http.Listen(last_port) ? last_port : 0;
    for (int candidate = first; port == 0 && candidate <= last; ++candidate) {
        if (running_->http.Listen(candidate)) {
            port = candidate;
        }
    }
    if (port == 0) {
        ChangeStatus([](ServiceStatus& status) { status.state = State::kNoPort; });
        Log(L"MCP 服务没有启动：端口 " + std::to_wstring(first) + L" 到 " + std::to_wstring(last) + L" 都被占用");
        return;
    }
    // 要在登记之前：登记以后别的 IDE 随时会来通知，加入共用端口可能马上就在另一个线程上做完了，不能再盖掉它的结果。
    ChangeStatus([&](ServiceStatus& status) {
        status.state = State::kRunning;
        status.port = status.own_port = port;
        status.problem = Problem::kJoining;
    });
    running_->registration.Announce(port);  // 要在监听共用端口之前，见 shared_port::Join
    running_->joining.Post([this] { JoinSharedPort(); });
}

void McpService::JoinSharedPort() {
    if (running_->joined) {
        return;  // 别的 IDE 通知的时候，自己正好也加入了
    }
    const int own_port = Status().own_port;
    shared_port::JoinResult result;
    // 占着端口的进程可能就在检查的时候退出，没有什么可等的了，所以再试一次。
    // 只补一次：也可能是它一直查不到，或者打不开。
    for (int attempt = 0; attempt < 2 && !running_->stopping; ++attempt) {
        result = shared_port::Join(own_port, running_->leaving);
        if (result.socket != 0 || running_->holder.Start(result.holder, running_->registration.window(),
                                                         instances::Registration::kNotify, running_->leaving)) {
            break;
        }
    }
    const auto [socket, problem, holder] = result;
    if (socket != 0) {
        running_->joined = true;
        running_->http.Share(socket);
        running_->registration.Publish(socket);
    } else if (running_->stopping) {
        return;
    }
    const int port = socket != 0 ? SharedPort() : own_port;
    ChangeStatus([&](ServiceStatus& status) {
        status.port = port;
        status.problem = problem;
    });
    const std::wstring note = socket != 0 ? L"自己的端口是 " + std::to_wstring(own_port)
                                          : std::to_wstring(SharedPort()) + L" " + Describe(problem);
    Log(L"MCP 服务已启动：http://127.0.0.1:" + std::to_wstring(port) + L"/mcp，" + note);
}

void McpService::Stop() {
    if (!running_) {
        return;
    }
    if (busy()) {
        running_->main_thread.AfterJob([this] { Stop(); });
        return;
    }
    running_->stopping = true;  // 正在转发的请求马上放弃，不等对方
    running_->leaving.Cancel();
    background_.Wait();  // 可能还在选端口
    running_->joining.Wait();
    const bool joined = running_->joined;
    running_.reset();
    if (joined) {
        // 要在套接字关闭以后。有的 IDE 没能和自己共用，它们等的是进程退出，而现在只是停止服务。
        instances::NotifyWaiting();
    }
    ChangeStatus([](ServiceStatus& status) { status.state = State::kStopped; });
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

template <class Change>
void McpService::ChangeStatus(Change change) {
    const std::lock_guard lock(mutex_);
    change(status_);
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
