// 几个 IDE 共用一个端口：每个子进程代替一个 IDE，各跑一个完整的 McpService。
// 覆盖同时启动、让出连接、结束、挂起、停止、打开进程很慢、端口被别人占着又放开，以及旧系统。不需要易语言。
#include "http_client.h"

#include <aclapi.h>
#include <detours.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <set>
#include <thread>
#include <vector>

#include "background.h"
#include "ide_child.h"
#include "mcp_service.h"
#include "shared_port.h"
#include "text.h"

using namespace std::chrono_literals;
using nlohmann::json;
using shared_port::Problem;

namespace {

// ---------------------------------------------------------------- 子进程

// 别的进程只能等自己退出，不能复制句柄。以管理员身份运行的 IDE，在权限低的 IDE 看来就是这样。
void LockProcess() {
    SID everyone{SID_REVISION, 1, SECURITY_WORLD_SID_AUTHORITY, {SECURITY_WORLD_RID}};
    alignas(ACL) std::byte buffer[128];
    ACL* const acl = reinterpret_cast<ACL*>(buffer);
    InitializeAcl(acl, sizeof(buffer), ACL_REVISION);
    AddAccessAllowedAce(acl, ACL_REVISION, SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, &everyone);
    SetSecurityInfo(GetCurrentProcess(), SE_KERNEL_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, acl, nullptr);
}

// 装了安全软件的电脑上，一个进程第一次打开别的进程可能要停几秒，之后就很快。
// 拦在最底下的 kernelbase.dll，系统组件自己打开进程时也一样慢。
DWORD g_open_delay = 0;
std::atomic<bool> g_opened = false;
decltype(&OpenProcess) g_open_process = nullptr;

HANDLE WINAPI SlowOpenProcess(DWORD access, BOOL inherit, DWORD process) {
    if (process != GetCurrentProcessId() && !g_opened.exchange(true)) Sleep(g_open_delay);
    return g_open_process(access, inherit, process);
}

void SlowDown(DWORD delay) {
    g_open_delay = delay;
    g_open_process = reinterpret_cast<decltype(&OpenProcess)>(
        reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"kernelbase.dll"), "OpenProcess")));
    DetourTransactionBegin();
    DetourAttach(&g_open_process, SlowOpenProcess);
    DetourTransactionCommit();
}

// 没装 SP1 的 Windows 7 不认“不让子进程继承”这个标志。
std::atomic<int> g_rejected = 0;
decltype(&WSASocketW) g_wsa_socket = WSASocketW;

SOCKET WSAAPI OldSocket(int family, int type, int protocol, WSAPROTOCOL_INFOW* info, GROUP group, DWORD flags) {
    if (flags & WSA_FLAG_NO_HANDLE_INHERIT) {
        ++g_rejected;
        WSASetLastError(WSAEINVAL);
        return INVALID_SOCKET;
    }
    return g_wsa_socket(family, type, protocol, info, group, flags);
}

void UseOldSockets() {
    DetourTransactionBegin();
    DetourAttach(&g_wsa_socket, OldSocket);
    DetourTransactionCommit();
}

// 只占着共用端口，不处理连接。
int RunOccupier() {
    const SOCKET socket = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    const sockaddr_in address = Loopback(instances::SharedPort());
    const bool ok = bind(socket, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0 && listen(socket, 1) == 0;
    std::cout << (ok ? "ok" : "failed") << std::endl;
    std::string line;
    std::getline(std::cin, line);
    return 0;
}

// 从标准输入逐行读命令，在主线程执行，做完输出一行耗时（毫秒）。输入关闭就退出。
int RunIde() {
    DropPrivileges();
    const HWND window = CreateWindowW(L"STATIC", L"", WS_OVERLAPPEDWINDOW, 0, 0, 0, 0, nullptr, nullptr, nullptr, nullptr);
    std::atomic<bool> building = false;
    Background background;
    McpService* self = nullptr;
    McpService service(window, background, [&](MainThread&) {
        return std::vector<Tool>{{"status", "", std::to_string(GetCurrentProcessId()), [&](int port, const json&) {
            const ServiceStatus status = self->Status();
            return json{{"pid", GetCurrentProcessId()}, {"received_on", port}, {"port", status.port},
                        {"running", status.state == ServiceStatus::State::kRunning},
                        {"problem", static_cast<int>(status.problem)}, {"rejected", g_rejected.load()}};
        }}};
    }, [&] { return building.load(); });
    self = &service;
    service.Start();

    const DWORD main_thread = GetCurrentThreadId();
    MSG message;
    PeekMessageW(&message, nullptr, 0, 0, PM_NOREMOVE);  // 先有消息队列，后面才能投递
    std::cout << "ok" << std::endl;
    std::thread([main_thread] {
        std::string line;
        while (std::getline(std::cin, line)) PostThreadMessageW(main_thread, WM_APP, static_cast<WPARAM>(line[0]), 0);
        PostThreadMessageW(main_thread, WM_QUIT, 0, 0);
    }).detach();
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        if (message.hwnd || message.message != WM_APP) {
            DispatchMessageW(&message);
            continue;
        }
        const auto start = Clock::now();
        switch (message.wParam) {
            case 'b': building = true; break;
            case 'i': building = false; break;
            case 's': service.Stop(); break;
            case 'r': service.Start(); break;
            case 'w': background.Wait(); break;  // 设置页关闭时会这样等
            default: break;
        }
        std::cout << Milliseconds(Clock::now() - start) << std::endl;
    }
    return 0;
}

// ---------------------------------------------------------------- 控制端

json Status(const Child& child) {
    const int own = child.port();
    return own == 0 ? json() : CallTool(own, "status").Json()["result"]["structuredContent"];
}

// 等它启动完，并且共用端口的状态是 problem。
bool WaitFor(const Child& child, Problem problem, std::chrono::milliseconds limit = 5s) {
    const auto deadline = Clock::now() + limit;
    json status;
    while (Clock::now() < deadline) {
        status = Status(child);
        if (status.is_object() && status["running"] == true && status["problem"] == static_cast<int>(problem)) {
            return status["port"] == (problem == Problem::kNone ? instances::SharedPort() : child.port());
        }
        Sleep(5);
    }
    std::printf("     status: %s\n", status.dump().c_str());
    return false;
}

// 连一下共用端口。能连上却没有人回答，说明有个监听套接字留在某个进程里没人管。
enum class Gate { kAnswers, kFree, kSilent };

Gate Probe() {
    const int port = instances::SharedPort();
    const SOCKET socket = Connect(port);
    if (socket == INVALID_SOCKET) return Gate::kFree;
    const DWORD limit = 3000;
    setsockopt(socket, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&limit), sizeof(limit));
    const std::string request = "GET / HTTP/1.1\r\nHost: 127.0.0.1:" + std::to_string(port) + "\r\n\r\n";
    send(socket, request.data(), static_cast<int>(request.size()), 0);
    char byte;
    const bool answered = recv(socket, &byte, 1, 0) == 1;
    closesocket(socket);
    return answered ? Gate::kAnswers : Gate::kSilent;
}

// 结束它，等它真正退出。
void End(const Child& child) {
    child.Kill();
    WaitForSingleObject(child.handle(), 5000);
}

// 等它监听自己的端口。
bool WaitForPort(const Child& child) {
    for (int i = 0; i < 1000 && child.port() == 0; ++i) Sleep(5);
    return child.port() != 0;
}

using Children = std::vector<std::unique_ptr<Child>>;

// 启动几个，全部用上共用端口才返回。simultaneous 时同时启动，否则一个一个来。
Children StartIdes(int count, bool simultaneous = false) {
    Children children;
    for (int i = 0; i < count; ++i) {
        children.push_back(std::make_unique<Child>());
        if (!simultaneous) CHECK(children.back()->Ready() && WaitFor(*children.back(), Problem::kNone));
    }
    if (simultaneous) {
        int joined = 0;
        for (const auto& child : children) joined += WaitFor(*child, Problem::kNone);
        CHECK(joined == count);
    }
    return children;
}

struct Load {
    int failed = 0;
    std::map<DWORD, int> served;  // 进程号 → 处理了几个
    std::vector<double> times;    // 毫秒

    double At(double part) {
        std::ranges::sort(times);
        return times.empty() ? 0 : times[static_cast<size_t>(part * static_cast<double>(times.size() - 1))];
    }
    void Print(const char* name) {
        std::printf("     %-34s median %6.2f ms, 95%% %6.2f ms, max %6.2f ms, served by", name, At(0.5), At(0.95), At(1));
        for (const auto& [id, count] : served) std::printf(" %d", count);
        std::printf(", failed %d\n", failed);
    }
    void Send(int port) {
        const auto start = Clock::now();
        // tools/list 总是由接到的那个直接回答，不管开着几个。工具的说明里写着它的进程号。
        const json reply = Post(port, R"({"jsonrpc":"2.0","id":1,"method":"tools/list"})",
                                "MCP-Protocol-Version: 2025-06-18\r\n").Json();
        times.push_back(Milliseconds(Clock::now() - start));
        const DWORD id = reply.is_object()
                             ? std::stoul(reply.value("/result/tools/0/description"_json_pointer, std::string("0"))) : 0;
        if (id == 0) ++failed;
        else ++served[id];
    }
};

// 一个接一个地发请求。
Load Send(int count, int port = instances::SharedPort()) {
    Load load;
    for (int i = 0; i < count; ++i) load.Send(port);
    return load;
}

// 在后台不停地发请求，直到 Finish。
class Traffic {
public:
    explicit Traffic(int clients) : loads_(static_cast<size_t>(clients)) {
        for (Load& load : loads_) {
            threads_.emplace_back([this, &load] {
                for (; !stop_; Sleep(2)) load.Send(instances::SharedPort());  // 不停顿会把系统的临时端口用光
            });
        }
    }
    Load Finish() {
        stop_ = true;
        for (std::thread& thread : threads_) thread.join();
        Load all;
        for (const Load& load : loads_) {
            all.failed += load.failed;
            for (const auto& [id, count] : load.served) all.served[id] += count;
            all.times.insert(all.times.end(), load.times.begin(), load.times.end());
        }
        return all;
    }

private:
    std::atomic<bool> stop_ = false;
    std::vector<Load> loads_;
    std::vector<std::thread> threads_;
};

unsigned long long CpuCycles(HANDLE process) {
    ULONG64 cycles = 0;
    QueryProcessCycleTime(process, &cycles);
    return cycles;
}

// 只开一个：线程数、空闲时的 CPU、耗时。
void TestSingle() {
    const Children ides = StartIdes(1);
    Load load = Send(300);
    load.Print("1 process");
    CHECK(load.failed == 0);
    // 忙的时候多开的线程，空闲 5 秒后退出。退完就继续，最多等 6 秒。
    const auto service_threads = [&] { return ThreadCount(ides[0]->id()) - 2; };  // 减去子进程自己的主线程和读命令的线程
    for (const auto deadline = Clock::now() + 6s; service_threads() > 3 && Clock::now() < deadline;) Sleep(100);
    const int threads = service_threads();
    std::printf("     service threads %d\n", threads);
    CHECK(threads <= 3);
    // 要防的是有人在轮询，那样每次量都不会是 0。系统偶尔唤醒一次不算，所以最多量 3 次，有一次是 0 就行。
    bool quiet = false;
    for (int attempt = 0; attempt < 3 && !quiet; ++attempt) {
        const auto before = CpuCycles(ides[0]->handle());
        Sleep(3000);
        const auto used = CpuCycles(ides[0]->handle()) - before;
        std::printf("     idle cycles in 3 s: %llu\n", used);
        quiet = used == 0;
    }
    CHECK(quiet);
}

// 几个同时启动，每次都全部用上共用端口，自己的端口互不相同。
void TestSimultaneous() {
    for (int round = 0; round < 5; ++round) {
        const Children ides = StartIdes(4, true);
        std::set<int> ports;
        for (const auto& ide : ides) ports.insert(ide->port());
        CHECK(ports.size() == 4 && !ports.contains(0) && !ports.contains(instances::SharedPort()));
        CHECK(Send(20).failed == 0);
    }
    CHECK(!CanConnect(instances::SharedPort()));  // 全部退出后端口马上释放
}

// 正在编译的先让给别人；全都在编译时自己接。让的时候不耽误自己端口上的请求。
void TestYield() {
    const Children ides = StartIdes(3);
    Load load = Send(300);
    load.Print("3 processes");
    CHECK(load.failed == 0);

    ides[0]->Do("b");
    load = Send(300);
    load.Print("3 processes, 1 building");
    CHECK(load.failed == 0 && load.served[ides[0]->id()] <= 3);  // 机器忙时，别人也可能 20 毫秒都没轮到

    for (const auto& ide : ides) ide->Do("b");
    Traffic traffic(2);
    Load own = Send(300, ides[0]->port());
    load = traffic.Finish();
    load.Print("3 processes, all building");
    own.Print("  own port meanwhile");
    CHECK(load.failed == 0 && own.failed == 0);
    CHECK(own.At(0.5) < 10);
    for (const auto& ide : ides) ide->Do("i");
}

// 一个连接叫醒所有进程，只有一个接得到。没接到的必须马上回去处理自己的端口，也要能马上停止。
void TestNobodyWaits() {
    const Children ides = StartIdes(4);
    int slow = 0;
    for (int i = 0; i < 300; ++i) {
        CHECK_QUIET(Send(1).failed == 0);
        for (const auto& ide : ides) {
            const auto start = Clock::now();
            CHECK_QUIET(Send(1, ide->port()).failed == 0);
            slow += Clock::now() - start > 500ms;
        }
    }
    CHECK(slow == 0);
    double longest = 0;
    for (int i = 0; i < 20; ++i) {
        CHECK_QUIET(Send(3).failed == 0);
        const Child& ide = *ides[static_cast<std::size_t>(i) % 4];
        longest = std::max(longest, ide.Do("s"));
        ide.Do("r");
        CHECK_QUIET(WaitFor(ide, Problem::kNone));
    }
    std::printf("     longest stop %.1f ms\n", longest);
    CHECK(longest < 300);
}

// 请求不断的时候，有 IDE 加入，有 IDE 开始和结束编译，一个请求都不能失败。
void TestJoinUnderLoad() {
    Children ides = StartIdes(1);
    Traffic traffic(4);
    for (int i = 0; i < 3; ++i) {
        for (auto& ide : StartIdes(1)) ides.push_back(std::move(ide));
        ides[0]->Do("b");
        Sleep(200);
        ides[0]->Do("i");
    }
    Load load = traffic.Finish();
    load.Print("4 clients while others join");
    CHECK(load.failed == 0 && load.served.size() == 4);
}

// 逐个结束、挂起、停止。只在没有请求正在处理时动手：已经被那个进程接走的请求当然会断。
void TestLeaving() {
    Children ides = StartIdes(3);
    ides[0]->Kill();  // 最早监听端口的那个
    Load load = Send(100);
    load.Print("creator killed");
    ides.erase(ides.begin());
    CHECK(load.failed == 0 && load.served.size() == 2);

    for (auto& ide : StartIdes(1)) ides.push_back(std::move(ide));  // 向后来的要
    CHECK(Send(20).failed == 0);

    ides[0]->Suspend();
    load = Send(100);
    load.Print("one suspended");
    CHECK(load.failed == 0 && !load.served.contains(ides[0]->id()));
    const auto start = Clock::now();
    for (auto& ide : StartIdes(1)) ides.push_back(std::move(ide));  // 问到挂起的也能很快换下一个
    std::printf("     joined in %.0f ms with one suspended\n", Milliseconds(Clock::now() - start));
    CHECK(Clock::now() - start < 3s);
    ides[0]->Resume();

    // 停掉一个：只关自己那一份，从列表里消失。重新打开又加入。
    const int port = ides[1]->port();
    const double stopping = ides[1]->Do("s");
    std::printf("     stopped in %.1f ms\n", stopping);
    CHECK(stopping < 500 && ides[1]->port() == 0 && !CanConnect(port));
    load = Send(100);
    load.Print("one stopped");
    CHECK(load.failed == 0 && !load.served.contains(ides[1]->id()));
    ides[1]->Do("r");
    CHECK(WaitFor(*ides[1], Problem::kNone) && ides[1]->port() == port);
    CHECK(Send(20).failed == 0);
}

// 打开进程要停几秒。慢的时候自己的端口照常，停止服务不用等，最后总能共用。
// 不管中途谁停止、谁退出，共用端口要么有人回答，要么已经释放。
void TestSlow() {
    for (const int delay : {1500, 4000}) {
        const std::wstring mode = L"--slow " + std::to_wstring(delay);
        const auto limit = std::chrono::milliseconds(delay) + 2s;
        const Child first(mode.c_str());
        CHECK(WaitFor(first, Problem::kNone));
        const auto start = Clock::now();
        const Child second(mode.c_str());
        CHECK(WaitForPort(second) && Clock::now() - start < 1s);
        Load own = Send(50, second.port());
        CHECK(own.failed == 0 && own.At(1) < 200);
        CHECK(Status(second)["problem"] == static_cast<int>(Problem::kJoining));  // 还没好，说得出原因
        CHECK(second.Do("w") < 300);
        CHECK(WaitFor(second, Problem::kNone, limit));
        std::printf("     joined in %.0f ms, opening a process takes %d ms\n", Milliseconds(Clock::now() - start), delay);
        End(first);
        CHECK(Probe() == Gate::kAnswers && WaitFor(second, Problem::kNone));
        const Child third(mode.c_str());
        CHECK(WaitFor(third, Problem::kNone, limit));
        End(second);
        CHECK(Probe() == Gate::kAnswers);
        End(third);
        CHECK(Probe() == Gate::kFree);
    }
    for (const bool stop_first : {false, true}) {  // 要的一方停止服务，进程还在。之后先后停止另一个，或者自己重新打开
        const Child first(L"--slow 1500"), second(L"--slow 1500");
        CHECK(WaitForPort(first) && WaitForPort(second));
        CHECK(WaitFor(first, Problem::kNone) || WaitFor(second, Problem::kNone));
        const bool first_joined = Status(first)["problem"] == static_cast<int>(Problem::kNone);
        const Child& holder = first_joined ? first : second;
        const Child& asker = first_joined ? second : first;
        const double stopping = asker.Do("s");
        std::printf("     stopped in %.1f ms while joining\n", stopping);
        CHECK(stopping < 300);
        if (stop_first) {
            asker.Do("r");  // 上一次的还没有结果，又重新开始
            CHECK(WaitFor(asker, Problem::kNone, 4s));
            CHECK(holder.Do("s") < 300 && Probe() == Gate::kAnswers);
            CHECK(asker.Do("s") < 300 && Probe() == Gate::kFree);
        } else {
            Sleep(2500);  // 等迟到的结果
            End(holder);
            CHECK(Probe() == Gate::kFree);
            asker.Do("r");
            CHECK(WaitFor(asker, Problem::kNone) && Probe() == Gate::kAnswers);
        }
    }
    for (const bool stop : {false, true}) {  // 给的一方退出，或者停止服务
        const Child first(L"--slow 1500");
        CHECK(WaitFor(first, Problem::kNone));
        const Child second(L"--slow 1500");
        CHECK(WaitForPort(second));
        Sleep(200);
        if (stop) {
            const double stopping = first.Do("s");
            std::printf("     stopped in %.1f ms while the other joins\n", stopping);
            CHECK(stopping < 300);
        } else {
            End(first);
        }
        CHECK(WaitFor(second, Problem::kNone, 4s) && Probe() == Gate::kAnswers);
        Sleep(1500);
        CHECK(Send(20).failed == 0);
        End(second);
        CHECK(Probe() == Gate::kFree);
    }
    {  // 一个冻住，另一个正常
        const Child frozen(L"--slow 1500");
        CHECK(WaitFor(frozen, Problem::kNone));
        const Child normal(L"--slow 1500");
        CHECK(WaitFor(normal, Problem::kNone, 4s));
        frozen.Suspend();
        const Child third(L"--slow 1500");
        CHECK(WaitFor(third, Problem::kNone, 4s));
        End(normal);
        CHECK(Send(20).failed == 0);
        End(third);
        const Child fourth(L"--slow 1500");  // 只剩冻住的
        CHECK(WaitFor(fourth, Problem::kNone, 4s) && Send(20).failed == 0);
        End(frozen);
        CHECK(Probe() == Gate::kAnswers);
        End(fourth);
        CHECK(Probe() == Gate::kFree);
    }
}

// 用不了共用端口时只用自己的，并且说得出原因；占着它的进程一退出就自动用上。
void TestProblems() {
    {
        const Child occupier(L"--occupy");
        CHECK(occupier.Ready());
        const Child first, second;
        CHECK(WaitFor(first, Problem::kOccupied) && WaitFor(second, Problem::kOccupied));
        CHECK(Send(20, first.port()).failed == 0 && Send(20, second.port()).failed == 0);
        CHECK(first.Do("s") < 500);  // 还在等占用者退出时也能马上停
        first.Do("r");
        CHECK(WaitFor(first, Problem::kOccupied));
        occupier.Kill();
        CHECK(WaitFor(first, Problem::kNone) && WaitFor(second, Problem::kNone));
        CHECK(Send(50).failed == 0);
    }
    {
        const Child holder(L"--locked");
        CHECK(WaitFor(holder, Problem::kNone));
        const Child ide;
        CHECK(WaitFor(ide, Problem::kRefused) && Send(20, ide.port()).failed == 0);
        CHECK(Send(20).served.size() == 1);
        holder.Kill();
        CHECK(WaitFor(ide, Problem::kNone) && Send(20).failed == 0);
    }
}

// 每加入一次（不管成没成功）都写一行日志。
int Joins(const TestData& data) {
    std::ifstream file(data.path / "ELinker" / "logs" / "ELinker.log", std::ios::binary);
    const std::string text(std::istreambuf_iterator<char>(file), {});
    const std::string line = ToUtf8(L"MCP 服务已启动");
    int count = 0;
    for (std::size_t at = 0; (at = text.find(line, at)) != std::string::npos; ++at) ++count;
    return count;
}

// 占着共用端口的 IDE 只停止服务，进程不退出：用不了它那一份的，这时马上自己监听。
void TestHolderStops(const TestData& data) {
    {
        const Child holder(L"--locked");
        CHECK(WaitFor(holder, Problem::kNone));
        const Child first, second;
        CHECK(WaitFor(first, Problem::kRefused) && WaitFor(second, Problem::kRefused));
        const double stopping = holder.Do("s");
        std::printf("     stopped in %.1f ms with two others waiting\n", stopping);
        CHECK(stopping < 300);
        CHECK(WaitFor(first, Problem::kNone) && WaitFor(second, Problem::kNone) && Send(20).failed == 0);
        holder.Do("r");
        CHECK(WaitFor(holder, Problem::kNone));
    }
    {  // 谁也不能共用谁的：一个用上，其他的继续等，不会你通知我、我通知你
        Children ides;
        for (int i = 0; i < 4; ++i) ides.push_back(std::make_unique<Child>(L"--locked"));
        const auto joined = [&] {
            return std::ranges::count_if(ides, [](const auto& ide) {
                const json status = Status(*ide);
                return status.is_object() && status["problem"] == static_cast<int>(Problem::kNone);
            });
        };
        for (const auto& ide : ides) CHECK(WaitForPort(*ide));
        for (int i = 0; i < 500 && joined() == 0; ++i) Sleep(10);
        Sleep(1000);
        CHECK(joined() == 1);
        const auto holder = std::ranges::find_if(ides, [](const auto& ide) { return Status(*ide)["problem"] == 0; });
        const int before = Joins(data);
        (*holder)->Do("s");
        Sleep(2500);  // 用不了时一次加入要半秒，每个最多两次
        CHECK(joined() == 1);
        const int after = Joins(data);
        Sleep(1500);
        std::printf("     %d joins after one stopped, %d more later\n", after - before, Joins(data) - after);
        CHECK(after - before >= 3 && after - before <= 6 && Joins(data) == after);  // 停止的通知一次，用上的再通知一次
    }
}

// 查到了占用者，还没开始等它，它就退出了；或者正在打开它的时候停止服务。
void TestOccupierLeaves() {
    {
        const Child occupier(L"--occupy");
        CHECK(occupier.Ready());
        const Child ide(L"--slow 1500");
        CHECK(WaitForPort(ide));
        Sleep(500);  // 已经在打开占用者的进程
        CHECK(Status(ide)["problem"] == static_cast<int>(Problem::kJoining));
        End(occupier);
        CHECK(WaitFor(ide, Problem::kNone, 4s) && Send(20).failed == 0);
    }
    {
        const Child occupier(L"--occupy");
        CHECK(occupier.Ready());
        const Child ide(L"--slow 3000");
        CHECK(WaitForPort(ide));
        Sleep(500);
        const double stopping = ide.Do("s");
        std::printf("     stopped in %.1f ms while opening the occupier\n", stopping);
        CHECK(stopping < 300);
        ide.Do("r");
        CHECK(WaitFor(ide, Problem::kOccupied));
        End(occupier);
        CHECK(WaitFor(ide, Problem::kNone) && Send(20).failed == 0);
    }
}

// 登记以后马上收到通知，加入得比自己写状态还快：最后的状态要对。
void TestSlowAnnounce() {
    const Child slow(L"--slow-announce 1500");
    CHECK(WaitForPort(slow));
    const Child other;
    CHECK(WaitFor(other, Problem::kNone));
    CHECK(WaitFor(slow, Problem::kNone));
    Sleep(1700);
    CHECK(WaitFor(slow, Problem::kNone, 500ms));
}

// 系统不认新的标志，照样能监听、复制和接受连接。
void TestOldSockets() {
    const Child old(L"--old-sockets");
    CHECK(WaitFor(old, Problem::kNone));
    CHECK(Send(20).failed == 0);  // 只有它，监听和接受都走旧的办法
    CHECK(Status(old)["rejected"] >= 21);
    const Child second(L"--old-sockets");
    CHECK(WaitFor(second, Problem::kNone));
    End(old);
    CHECK(Send(20).failed == 0);
}

}  // namespace

int main(int argc, char** argv) {
    const WinsockScope winsock;
    const std::string mode = argc > 1 ? argv[1] : "";
    if (mode == "--occupy") return RunOccupier();
    if (mode == "--locked") LockProcess();
    if (mode == "--slow") SlowDown(std::stoul(argv[2]));
    if (mode == "--slow-announce") SlowDownAnnounce(std::stoul(argv[2]));
    if (mode == "--old-sockets") UseOldSockets();
    if (!mode.empty()) return RunIde();

    const TestData data;
    KillChildrenOnExit();

    TestSingle();
    TestSimultaneous();
    TestYield();
    TestNobodyWaits();
    TestJoinUnderLoad();
    TestLeaving();
    TestSlow();
    TestProblems();
    TestHolderStops(data);
    TestOccupierLeaves();
    TestSlowAnnounce();
    TestOldSockets();
    return Failures();
}
