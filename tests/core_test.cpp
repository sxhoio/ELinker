// 不依赖 IDE 的部分：标题解析、设置和日志、主线程派发、端口选择。协议和 HTTP 在另外两个文件里。
#include "http_client.h"

#include <algorithm>
#include <atomic>
#include <ctime>
#include <set>
#include <thread>

#include "app_data.h"
#include "check.h"
#include "background.h"
#include "hash.h"
#include "ide/project.h"
#include "ide_title.h"
#include "main_thread.h"
#include "mcp_service.h"
#include "text.h"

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

// 设置的读写、日志的内容和大小限制。用户名是中文时 %LOCALAPPDATA% 里就有中文。
void TestAppData(const std::filesystem::path& root) {
    const std::filesystem::path local = root / L"中文 目录";
    std::filesystem::create_directories(local);
    SetEnvironmentVariableW(L"LOCALAPPDATA", local.c_str());
    const std::wstring config = (local / L"ELinker" / L"config.json").wstring();

    CHECK(LoadConfig().allow_connections);  // 没有文件时用默认值
    SaveConfig({false});
    CHECK(ReadFileBytes(config, 4096) == R"({"allow_connections":false,"allow_save":false,"check_updates":true,"last_update_check":0,"latest_version":""})");
    CHECK(!LoadConfig().allow_connections);
    SaveConfig({true});  // 覆盖，不留下旧内容
    CHECK(ReadFileBytes(config, 4096) == R"({"allow_connections":true,"allow_save":false,"check_updates":true,"last_update_check":0,"latest_version":""})");
    for (const char* bad : {"", "{", "[false]", R"({"allow_connections":"false"})", R"({"allow_connections":0})"}) {
        CHECK(WriteFileBytes(config, bad) && LoadConfig().allow_connections);
    }

    // 允许 AI 保存工程：默认不允许，内容不对时也不允许。改别的设置不影响它。
    CHECK(!Config{}.allow_save && !LoadConfig().allow_save);
    for (const char* bad : {R"({"allow_connections":true})", R"({"allow_save":"true"})", R"({"allow_save":1})"}) {
        CHECK(WriteFileBytes(config, bad) && !LoadConfig().allow_save);
    }
    EditConfig([](Config& each) { each.allow_save = true; });
    EditConfig([](Config& each) { each.latest_version = "9"; });
    CHECK(LoadConfig().allow_save && LoadConfig().allow_connections && LoadConfig().latest_version == "9");

    // 读写整个文件：任意字节、超过一次读取的大小、追加、限制长度、打不开。
    const std::wstring file = (local / L"数据.bin").wstring();
    std::string bytes;
    for (int i = 0; i < 10000; ++i) bytes += static_cast<char>(i % 256);
    CHECK(WriteFileBytes(file, bytes) && ReadFileBytes(file, 1 << 20) == bytes);
    CHECK(ReadFileBytes(file, 8) == bytes.substr(0, 8) && ReadFileBytes(file, 5000) == bytes.substr(0, 5000));
    CHECK(WriteFileBytes(file, "tail", true) && ReadFileBytes(file, 1 << 20) == bytes + "tail");
    CHECK(WriteFileBytes(file, "") && ReadFileBytes(file, 8).empty());
    CHECK(ReadFileBytes((local / L"没有.bin").wstring(), 8).empty());
    CHECK(!WriteFileBytes((local / L"没有" / L"a.bin").wstring(), "a"));

    // 日志：一条一行，控制字符换成空格，过长的截到 1000 个字符。
    const std::wstring log = LogFolder() + L"\\ELinker.log";
    const std::wstring old_log = LogFolder() + L"\\ELinker.old.log";
    DeleteFileW(log.c_str());
    Log(L"中文\r\n伪造\t行");
    Log(std::wstring(5000, L'长'));
    const std::string text = ReadFileBytes(log, 1 << 20);
    const std::string process = " [" + std::to_string(GetCurrentProcessId()) + "] ";
    const size_t first_end = text.find("\r\n");
    CHECK(std::ranges::count(text, '\n') == 2 && text.ends_with("\r\n"));
    CHECK(text.substr(0, first_end).ends_with(process + ToUtf8(L"中文  伪造 行")));
    CHECK(text.substr(first_end + 2).find(process + ToUtf8(std::wstring(1000, L'长')) + "\r\n") == 23);

    // 超过 1 MiB 就换一个文件，旧的只留一份。
    CHECK(WriteFileBytes(log, std::string(1024 * 1024 + 1, 'a')));
    CHECK(WriteFileBytes(old_log, "older"));
    Log(L"换文件");
    CHECK(ReadFileBytes(old_log, 4 << 20).size() == 1024 * 1024 + 1);
    CHECK(ReadFileBytes(log, 4096).ends_with(ToUtf8(L"换文件") + "\r\n") && ReadFileBytes(log, 4096).size() < 100);

    SetEnvironmentVariableW(L"LOCALAPPDATA", root.c_str());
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

// IDE 短暂忙：任务什么都没做就抛出 brief，由等待的线程过一会儿再试。
void TestBriefBusy(HWND window) {
    constexpr auto kWait = 2000ms;   // 和产品一样长，下面的时间判断才有足够的余量
    constexpr auto kSlack = 1500ms;  // 慢机器可以多花这么久；小于 kWait，等了两倍时间仍能查出来
    MainThread main_thread(window, 5s, kWait);
    struct Tried {
        std::string text;
        int attempts = 0;  // 主线程上执行了几次
        int written = 0;   // 真正做了几次
        Clock::duration elapsed{};
    };
    std::atomic<bool> connected = true;
    std::atomic<int> attempts = 0;
    // 前 failures 次忙。calls 是一次请求里连续访问几次。
    const auto run = [&](int failures, bool brief, bool in_request, int calls, auto meanwhile,
                         std::chrono::milliseconds limit = 30s) {
        Tried tried;
        std::atomic<bool> finished = false;
        attempts = 0;
        std::thread worker([&] {
            const auto is_connected = [&] { return connected.load(); };
            std::optional<RequestScope> scope;
            if (in_request) scope.emplace(is_connected, limit);
            const auto start = Clock::now();
            for (int i = 0; i < calls; ++i) {
                int count = 0;
                RequestScope::ConfirmNextCall();
                try {
                    main_thread.Call([&] {
                        ++attempts;
                        if (count++ < failures) {
                            throw project::Error(project::Error::Reason::kBusy, "忙", brief);
                        }
                        return ++tried.written;
                    });
                    tried.text += "done ";
                } catch (const project::Error& error) {
                    tried.text += std::string(error.what()) + " ";
                } catch (const MainThreadBusy&) {
                    tried.text += "busy ";
                } catch (const MainThreadStopped&) {
                    tried.text += "stopped ";
                }
            }
            tried.elapsed = Clock::now() - start;
            finished = true;
        });
        meanwhile();
        CHECK(Pump([&] { return finished.load(); }));
        worker.join();
        tried.attempts = attempts;
        return tried;
    };
    const auto nothing = [] {};
    const auto until_tried = [&] { Pump([&] { return attempts.load() >= 2; }); };

    for (const bool in_request : {false, true}) {
        const Tried soon = run(1, true, in_request, 1, nothing);  // 一会儿就好：只做一次
        CHECK(soon.text == "done " && soon.attempts == 2 && soon.written == 1 && soon.elapsed < kWait);
        const Tried never = run(1 << 30, true, in_request, 1, nothing);  // 一直忙：等满后返回原来的提示
        CHECK(never.text == "忙 " && never.written == 0 && never.elapsed > kWait - 50ms && never.elapsed < kWait + kSlack);
    }
    const Tried other = run(1, false, true, 1, nothing);  // 开着菜单之类，不等
    CHECK(other.text == "忙 " && other.attempts == 1 && other.written == 0);

    // 一次请求里的几次共用这段时间。
    const Tried shared = run(1 << 30, true, true, 3, nothing);
    CHECK(shared.text == "忙 忙 忙 " && shared.elapsed < kWait + kSlack);

    // 等待期间请求方断开、服务停止，都立即放弃，没有执行过。
    const Tried gone = run(1 << 30, true, true, 1, [&] { until_tried(); connected = false; });
    CHECK(gone.text == "忙 " && gone.written == 0 && gone.elapsed < kWait);
    connected = true;
    const Tried late = run(1 << 30, true, true, 1, nothing, 100ms);  // 从收到请求起太久了
    CHECK(late.text == "忙 " && late.written == 0 && late.elapsed < kWait);

    // 再试时开了对话框：不执行，也不超过等待时间。
    const Tried modal = run(2, true, true, 1, [&] {
        until_tried();
        EnableWindow(window, FALSE);
    });
    EnableWindow(window, TRUE);
    CHECK(modal.text == "忙 " && modal.written == 0 && modal.elapsed < kWait + kSlack);
    Pump([] { return false; }, 100ms);
    CHECK(modal.written == 0 && attempts == 2);

    const Tried stopped = run(1 << 30, true, true, 1, [&] { until_tried(); main_thread.Stop(); });
    CHECK(stopped.text == "stopped " && stopped.written == 0 && stopped.elapsed < kWait);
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

    // 请求方断开，或者从收到请求起拖得太久，动手前就作废；没有标明要动手的那些次不受影响。
    {
        std::atomic<bool> connected = true;
        const auto request = [&](std::chrono::milliseconds limit, bool confirm, auto while_waiting) {
            std::atomic<bool> finished = false;
            std::string text;
            std::thread worker([&] {
                const auto is_connected = [&] { return connected.load(); };
                const RequestScope scope(is_connected, limit);
                const auto call = [&] {
                    try {
                        main_thread.Call([&] { return ++executed; });
                        text += "done ";
                    } catch (const MainThreadBusy&) {
                        text += "busy ";
                    }
                };
                if (confirm) RequestScope::ConfirmNextCall();
                call();
                call();  // 确认只管一次
                finished = true;
            });
            while_waiting();
            CHECK(Pump([&] { return finished.load(); }));
            worker.join();
            return text;
        };
        const int before = executed;
        CHECK(request(10s, true, [] {}) == "done done ");
        CHECK(executed == before + 2);
        // 排队期间才断开，轮到它时也要发现。
        CHECK(request(10s, true, [&] { Sleep(100); connected = false; }) == "busy done ");
        CHECK(executed == before + 3);
        CHECK(request(10s, false, [] {}) == "done done ");
        connected = true;
        CHECK(request(50ms, true, [] { Sleep(100); }) == "busy done ");
        CHECK(executed == before + 6);
        RequestScope::ConfirmNextCall();  // 不是在处理请求，什么都不做
        executed = before;
    }

    TestBriefBusy(window);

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

    // 大量排队：我们的消息最多一条，每次只做一个任务，中间先处理别的消息；任务按排队的先后全部做完。
    {
        constexpr int kJobs = 50;
        std::vector<int> order;
        std::vector<std::thread> workers;
        std::atomic<int> entered = 0, returned = 0;
        MainThread busy(window, 10s);
        for (int i = 0; i < kJobs; ++i) {
            workers.emplace_back([&, i] {
                ++entered;
                busy.Call([&, i] { order.push_back(i); return 0; });
                ++returned;
            });
            while (entered <= i) Sleep(1);
            Sleep(10);  // 让它们依次排进去，主线程这时不处理消息
        }
        CHECK(order.empty());
        int most = 0;      // 队列里我们的消息最多有几条
        int batch = 0;     // 处理一条消息做了几个任务，最多的一次
        int waited = 0;    // 用户的消息排在几个任务后面
        constexpr UINT kInput = WM_APP + 100;
        PostThreadMessageW(GetCurrentThreadId(), kInput, 0, 0);
        const auto deadline = Clock::now() + 10s;
        while (returned < kJobs && Clock::now() < deadline) {
            std::vector<MSG> queue;
            MSG message;
            while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) queue.push_back(message);
            most = std::max(most, static_cast<int>(std::ranges::count(queue, WM_APP + 0u, &MSG::message)));
            for (const MSG& each : queue) {
                const std::size_t before = order.size();
                if (each.message == kInput) {
                    waited = static_cast<int>(before);
                } else {
                    DispatchMessageW(&each);
                }
                batch = std::max(batch, static_cast<int>(order.size() - before));
            }
        }
        for (std::thread& each : workers) each.join();
        CHECK(most == 1);
        CHECK(batch == 1);
        CHECK(waited <= 1);
        CHECK(order.size() == kJobs && std::ranges::is_sorted(order));
    }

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

// old_windows.cpp 顶替了标准库里的两个系统函数，用到它们的功能要照常。
void TestOldWindows(const std::filesystem::path& root) {
    const auto now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    CHECK(std::abs(std::difftime(now, std::time(nullptr))) <= 1);

    const std::filesystem::path folder = root / L"旧 系统";
    std::filesystem::create_directories(folder / "a" / "b");
    const std::filesystem::path file = folder / "a" / L"只读.txt";
    CHECK(WriteFileBytes(file.wstring(), "x"));
    const auto time = std::filesystem::last_write_time(file) - std::chrono::hours(48);
    std::filesystem::last_write_time(file, time);
    CHECK(std::filesystem::last_write_time(file) == time);
    CHECK(std::filesystem::equivalent(folder / "a", folder / "a" / "b" / ".."));
    std::error_code error;
    CHECK(!std::filesystem::remove(folder / "none", error) && !error);
    std::filesystem::permissions(file, std::filesystem::perms::owner_read);
    CHECK(std::filesystem::remove_all(folder) == 4 && !std::filesystem::exists(folder));
}

void TestHash() {
    Sha256Hash hash;
    hash.Add("a");
    hash.Add("");
    hash.Add("bc");
    CHECK(hash.Finish() == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    CHECK(Sha256Hash().Finish() == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
}

int main() {
    const TestData data;
    const WinsockScope winsock;
    const HWND window = CreateWindowW(L"STATIC", L"", WS_OVERLAPPEDWINDOW, 0, 0, 0, 0, nullptr, nullptr, nullptr, nullptr);
    TestTitle();
    TestAppData(data.path);
    TestOldWindows(data.path);
    TestHash();
    TestMcp();
    TestMainThread(window);
    TestBackground();
    TestHttp();
    TestService(window);
    return Failures();
}
