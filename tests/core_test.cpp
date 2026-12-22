// 不依赖 IDE 的部分：标题解析、主线程派发、端口选择。协议和 HTTP 在另外两个文件里。
#include "http_client.h"

#include <atomic>
#include <set>
#include <thread>

#include "check.h"
#include "background.h"
#include "ide_title.h"
#include "main_thread.h"
#include "mcp_service.h"

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

void TestHttp();
void TestMcp();

namespace {

// 处理消息直到条件成立或超时。
template <class Condition>
bool Pump(Condition condition, std::chrono::milliseconds timeout = 5s) {
    const auto deadline = Clock::now() + timeout;
    while (!condition()) {
        if (Clock::now() > deadline) return false;
        MSG message;
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&message);
        Sleep(1);
    }
    return true;
}

void TestTitle() {
    const std::set<std::wstring> files = {LR"(D:\工程\a.e)", LR"(D:\怪名 - [启动窗口] - x.e)", LR"(\\nas\share\b.e)"};
    const auto parse = [&](const std::wstring& title) {
        return ParseProjectPath(title, [&](const std::wstring& path) { return files.contains(path); }).value_or(L"-");
    };
    CHECK(parse(LR"(易语言-加密狗版 - D:\工程\a.e [无编译条件] - Windows窗口程序 - [程序集: 程序集1])") == LR"(D:\工程\a.e)");
    CHECK(parse(LR"(易语言-加密狗版 - D:\工程\a.e [无编译条件] - Windows窗口程序)") == LR"(D:\工程\a.e)");
    CHECK(parse(LR"(易语言 [正在运行] - D:\工程\a.e [调试] - Windows窗口程序 - [_启动窗口])") == LR"(D:\工程\a.e)");
    CHECK(parse(LR"(易语言 - D:\怪名 - [启动窗口] - x.e [无编译条件] - Windows控制台程序 - [常量数据表])") ==
          LR"(D:\怪名 - [启动窗口] - x.e)");
    CHECK(parse(LR"(易语言 - \\nas\share\b.e [无编译条件] - Windows动态链接库)") == LR"(\\nas\share\b.e)");
    CHECK(parse(L"易语言-加密狗版 - Windows窗口程序 - [起始页]") == L"-");
    CHECK(parse(LR"(易语言 - D:\已删除.e [无编译条件] - Windows窗口程序)") == L"-");
    CHECK(parse(L"") == L"-");
}

struct Outcome {
    std::atomic<bool> finished = false;
    std::string text;
    Clock::duration elapsed{};
};

// 在工作线程里调用一次，记录结果。
std::thread CallFromWorker(MainThread& main_thread, std::atomic<int>& executed, Outcome& outcome) {
    return std::thread([&] {
        const auto start = Clock::now();
        try {
            outcome.text = std::to_string(main_thread.Call([&] { return ++executed; }));
        } catch (const MainThreadBusy&) {
            outcome.text = "busy";
        } catch (const MainThreadStopped&) {
            outcome.text = "stopped";
        }
        outcome.elapsed = Clock::now() - start;
        outcome.finished = true;
    });
}

void TestMainThread(HWND window) {
    MainThread main_thread(window, 300ms);
    std::atomic<int> executed = 0;
    const auto run = [&](auto while_waiting) {
        Outcome outcome;
        std::thread worker = CallFromWorker(main_thread, executed, outcome);
        while_waiting(outcome);
        worker.join();
        return outcome.text;
    };
    const auto pump = [](Outcome& outcome) { Pump([&] { return outcome.finished.load(); }); };

    CHECK(run(pump) == "1");

    // 主线程不处理消息：到时间返回 busy，之后恢复也不会补执行。
    CHECK(run([](Outcome&) { Sleep(600); }) == "busy");
    Pump([] { return false; }, 300ms);
    CHECK(executed == 1);

    // 模态框：主线程在处理消息，但主窗口被禁用。
    EnableWindow(window, FALSE);
    CHECK(run(pump) == "busy");
    EnableWindow(window, TRUE);
    Pump([] { return false; }, 300ms);
    CHECK(executed == 1);

    // 期限内关掉模态框就照常执行。
    EnableWindow(window, FALSE);
    CHECK(run([&](Outcome& outcome) {
              Pump([] { return false; }, 100ms);
              EnableWindow(window, TRUE);
              pump(outcome);
          }) == "2");

    // 任务里处理消息时，不能插入另一个任务。
    std::atomic<bool> nested = false, overlapped = false, second_done = false;
    std::thread first([&] {
        main_thread.Call([&] {
            nested = true;
            Pump([] { return false; }, 100ms);
            nested = false;
            return 0;
        });
    });
    Pump([&] { return nested.load(); }, 0ms);
    std::thread second([&] {
        Sleep(30);
        main_thread.Call([&] { overlapped = nested.load(); return 0; });
        second_done = true;
    });
    CHECK(Pump([&] { return second_done.load(); }));
    first.join();
    second.join();
    CHECK(!overlapped);

    // 异常交还给调用方。
    std::string caught;
    std::atomic<bool> done = false;
    std::thread thrower([&] {
        try {
            main_thread.Call([]() -> int { throw std::runtime_error("boom"); });
        } catch (const std::runtime_error& error) {
            caught = error.what();
        }
        done = true;
    });
    Pump([&] { return done.load(); });
    thrower.join();
    CHECK(caught == "boom");

    // 停止时，等待中的调用立即返回，不需要主线程处理消息。
    Outcome waiting;
    std::thread worker = CallFromWorker(main_thread, executed, waiting);
    Sleep(50);
    main_thread.Stop();
    worker.join();
    CHECK(waiting.text == "stopped" && waiting.elapsed < 200ms);
    CHECK(run([](Outcome&) {}) == "stopped");
    CHECK(executed == 2);
}

std::vector<Tool> TestTools(MainThread& main_thread) {
    return {{"port", "", "", [](int port, const nlohmann::json&) { return nlohmann::json{{"port", port}}; }},
            {"wait", "", "", [&main_thread](int, const nlohmann::json&) -> nlohmann::json {
                 try {
                     return {{"value", main_thread.Call([] { return 1; })}};
                 } catch (const std::exception&) {
                     throw ToolError("cancelled");
                 }
             }}};
}

// 启动是异步的，等到有结果为止。返回是否在监听。
bool StartAndWait(McpService& service) {
    service.Start();
    while (service.Status().state == ServiceStatus::State::kStarting) Sleep(1);
    return service.Status().state == ServiceStatus::State::kRunning;
}

SOCKET Occupy(int port) {
    const SOCKET socket = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    const sockaddr_in address = Loopback(port);
    if (bind(socket, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0 || listen(socket, 1) != 0) {
        closesocket(socket);
        return INVALID_SOCKET;
    }
    return socket;
}

void TestService(HWND window) {
    Background background;
    McpService first(window, background, TestTools), second(window, background, TestTools);
    CHECK(StartAndWait(first) && StartAndWait(second));
    const int port = first.Status().port;
    CHECK(port >= McpService::kFirstPort && second.Status().port > port);
    CHECK(CallTool(port, "port").Json()["result"]["structuredContent"]["port"] == port);
    CHECK(CallTool(second.Status().port, "port").Json()["result"]["structuredContent"]["port"] == second.Status().port);
    CHECK(first.Status().client == "elinker-test" && first.Status().client_time.wYear > 2000);

    // 状态变化时投递消息。
    first.Observe(window, WM_APP);
    CallTool(port, "port");
    MSG message;
    CHECK(PeekMessageW(&message, window, WM_APP, WM_APP, PM_REMOVE));
    first.Observe(nullptr, 0);

    // 停止后立即连不上；重新打开恢复原端口，哪怕刚刚有过很多连接。
    for (int i = 0; i < 20; ++i) CallTool(port, "port");
    const SOCKET idle = Connect(port);  // 连上但什么都不发
    first.Stop();
    CHECK(!CanConnect(port) && first.Status().state == ServiceStatus::State::kStopped);
    char byte;
    CHECK(recv(idle, &byte, 1, 0) <= 0);  // 已有连接也断开了
    closesocket(idle);
    CHECK(StartAndWait(first) && first.Status().port == port);

    // 停着的时候原端口被别人占了，就换一个。
    first.Stop();
    const SOCKET other = Occupy(port);
    CHECK(other != INVALID_SOCKET && StartAndWait(first) && first.Status().port != port);
    closesocket(other);

    // 有请求在等主线程时停止服务：不死锁，也不用等满 5 秒。
    std::thread client([&] { CallTool(first.Status().port, "wait"); });
    Sleep(200);
    const auto start = Clock::now();
    first.Stop();
    CHECK(Clock::now() - start < 1s);
    client.join();

    // 所有端口都被占用。
    second.Stop();
    std::vector<SOCKET> sockets;
    for (int i = McpService::kFirstPort; i <= McpService::kLastPort; ++i) sockets.push_back(Occupy(i));
    CHECK(!StartAndWait(second) && second.Status().state == ServiceStatus::State::kNoPort);
    for (const SOCKET socket : sockets) closesocket(socket);
}

void TestBackground() {
    std::vector<int> order;
    DWORD first_thread = 0;
    {
        Background background;
        background.Post([&] { first_thread = GetCurrentThreadId(); order.push_back(1); });
        background.Post([] { throw std::runtime_error("boom"); });  // 不影响后面的工作
        background.Post([&] { order.push_back(2); });
        background.Wait();
        CHECK((order == std::vector{1, 2}) && first_thread != GetCurrentThreadId());
        background.Post([&] { Sleep(50); order.push_back(3); });
    }  // 析构时等工作做完
    CHECK(order.size() == 3);
}

}  // namespace

int main() {
    const TestData data;
    const WinsockScope winsock;
    const HWND window = CreateWindowW(L"STATIC", L"", WS_OVERLAPPEDWINDOW, 0, 0, 0, 0, nullptr, nullptr, nullptr, nullptr);
    TestTitle();
    TestMcp();
    TestMainThread(window);
    TestBackground();
    TestHttp();
    TestService(window);
    return Failures();
}
