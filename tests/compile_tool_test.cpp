// compile 先返回、以后再取结果。用假的编译代替 IDE，等待时间改短，不需要易语言。
#include "http_client.h"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <thread>
#include <vector>

#include "arguments.h"
#include "background.h"
#include "check.h"
#include "compile/linker.h"
#include "compile_tool.h"
#include "ide/project.h"
#include "main_thread.h"
#include "mcp_service.h"
#include "text.h"

using namespace std::chrono_literals;
using nlohmann::json;
using Clock = std::chrono::steady_clock;

namespace {

constexpr auto kLong = 10s;   // 等得到结果
constexpr auto kShort = 50ms;  // 等不到

const json kStart = {{"output_path", R"(C:\out\a.exe)"}};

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

template <class Condition>
bool WaitFor(Condition condition, std::chrono::milliseconds timeout = 5s) {
    const auto deadline = Clock::now() + timeout;
    while (!condition()) {
        if (Clock::now() > deadline) return false;
        Sleep(1);
    }
    return true;
}

struct Answer {
    bool failed = false;
    std::string text;  // 失败的说明
    json content;

    bool running() const { return !failed && content.value("running", false); }
    std::string id() const { return content.value("compile_id", ""); }
};

Answer Call(const Tool& tool, const json& arguments) {
    Answer answer;
    try {
        answer.content = tool.call(0, arguments);
    } catch (const ToolError& error) {
        answer = {true, error.what(), error.content};
    } catch (const std::exception& error) {
        answer = {true, std::string("内部：") + error.what(), nullptr};
    }
    return answer;
}

Answer Collect(const Tool& tool, const std::string& id) {
    return Call(tool, {{"compile_id", id}});
}

bool Has(const std::string& text, const std::string& part) {
    return text.find(part) != std::string::npos;
}

// 记下编译线程，用来确认它已经结束。
class ThreadWatch {
public:
    ~ThreadWatch() { Close(); }
    void Record() {
        Close();
        DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &thread_, SYNCHRONIZE, FALSE, 0);
    }
    bool Ended(DWORD timeout) const { return thread_ && WaitForSingleObject(thread_, timeout) == WAIT_OBJECT_0; }

private:
    void Close() {
        if (thread_) CloseHandle(thread_);
        thread_ = nullptr;
    }
    HANDLE thread_ = nullptr;
};

compile::Result Built(const compile::Request& request) {
    compile::Result result;
    result.ok = true;
    result.output_path = request.output_path;
    result.target = compile::Target::kWinExe;
    result.static_link = request.static_link.value_or(true);
    result.size = 4096;
    result.output = "写出成功";
    result.diagnostics.push_back({.message = "警告: 一", .warning = true});
    return result;
}

compile::Result Broken(const compile::Request& request) {
    compile::Result result = Built(request);
    result.ok = false;
    result.error = "编译失败：错误(1): 二";
    result.diagnostics.insert(result.diagnostics.begin(),
                              {.message = "错误(1): 二", .page = "程序集1", .line = 5, .first_line = 4, .context = {"a", "b"}});
    return result;
}

// 不碰主线程的假编译，放行以后才做完。
struct Fake {
    std::atomic<int> prepared = 0, entered = 0;
    std::atomic<bool> go = false;
    std::function<compile::Result(const compile::Request&)> finish = Built;
    ThreadWatch thread;

    Tool Make(std::chrono::milliseconds wait) {
        return MakeCompileTool(CompileBackend{
            .prepare =
                [this] {
                    ++prepared;
                    return json(R"(C:\工程.e)");
                },
            .run =
                [this](const compile::Request& request) {
                    thread.Record();
                    ++entered;
                    WaitFor([this] { return go.load(); }, 20s);
                    return finish(request);
                },
            .wait = wait,
        });
    }
};

json BuiltJson() {
    return {{"ok", true},
            {"error", nullptr},
            {"output_path", R"(C:\out\a.exe)"},
            {"target", "win_exe"},
            {"static", true},
            {"size", 4096},
            {"output", "写出成功"},
            {"prompts", json::array()},
            {"diagnostics", {{{"severity", "warning"}, {"message", "警告: 一"}, {"page", nullptr}, {"line", nullptr}, {"first_line", nullptr}, {"text", nullptr}}}},
            {"warning_count", 1},
            {"project_path", R"(C:\工程.e)"}};
}

void TestArguments() {
    Fake fake;
    fake.go = true;
    const Tool tool = fake.Make(kLong);
    CHECK(tool.name == "compile" && !tool.read_only && !tool.destructive);
    CHECK(CheckArguments(tool.input_schema, kStart).empty());
    CHECK(CheckArguments(tool.input_schema, {{"compile_id", "1-1"}}).empty());
    CHECK(!CheckArguments(tool.input_schema, {{"compile_id", 1}}).empty());

    const Answer missing = Call(tool, json::object());
    CHECK(missing.failed && Has(missing.text, "缺少参数 output_path") && Has(missing.text, "compile_id"));
    const json others = {{"output_path", "C:/a.exe"}, {"static", true}, {"target", "auto"}};
    for (const auto& [name, value] : others.items()) {
        const Answer both = Call(tool, {{"compile_id", "1-1"}, {name, value}});
        CHECK(both.failed && Has(both.text, "不能和 " + name + " 一起给"));
    }
    const Answer unknown = Collect(tool, "1-1");  // 还没有编译过
    CHECK(unknown.failed && unknown.content.is_null() && Has(unknown.text, "没有这个 compile_id"));
    CHECK(fake.prepared == 0 && fake.entered == 0);
}

void TestInTime() {
    Fake fake;
    fake.go = true;
    const Tool tool = fake.Make(kLong);
    const Answer done = Call(tool, kStart);
    CHECK(!done.failed && done.content == BuiltJson());  // 和以前完全一样，没有多出字段
    CHECK(fake.thread.Ended(2000));                      // 做完线程就结束
    const Answer again = Call(tool, {{"output_path", R"(C:\out\a.exe)"}, {"static", false}});
    CHECK(!again.failed && again.content["static"] == false && fake.entered == 2);
}

void TestLate() {
    Fake fake;
    const Tool tool = fake.Make(kShort);
    const auto begin = Clock::now();
    const Answer first = Call(tool, kStart);
    CHECK(first.running() && Clock::now() - begin >= kShort - 5ms && Clock::now() - begin < 5s);
    const std::string id = first.id();
    CHECK(first.content.size() == 4 && !id.empty() && first.content["project_path"] == R"(C:\工程.e)");
    CHECK(Has(first.content.value("note", ""), "compile_id"));

    // 没做完，再等一会儿。
    const Answer second = Collect(tool, id);
    CHECK(second.running() && second.id() == id);

    // 编译期间不能开始另一次，说明里有编号，断开过的 AI 也能接着取。
    const Answer other = Call(tool, kStart);
    CHECK(other.failed && Has(other.text, "正在编译") && Has(other.text, id) && fake.prepared == 1 && fake.entered == 1);
    CHECK(Collect(tool, id + "0").failed && Collect(tool, "").failed);

    // 等待期间做完，几个请求都立即拿到，可以重复取。
    fake.go = true;
    CHECK(fake.thread.Ended(5000));
    std::vector<Answer> answers(4);
    std::vector<std::thread> readers;
    for (Answer& answer : answers) readers.emplace_back([&] { answer = Collect(tool, id); });
    for (std::thread& reader : readers) reader.join();
    for (const Answer& answer : answers) CHECK(!answer.failed && answer.content == BuiltJson());
    CHECK(Collect(tool, id).content == BuiltJson());

    // 下一次编译开始后，旧的就没有了。
    fake.go = false;
    const Answer next = Call(tool, kStart);
    CHECK(next.running() && next.id() != id && fake.entered == 2);
    CHECK(Has(Collect(tool, id).text, "没有这个 compile_id"));
    fake.go = true;
    CHECK(fake.thread.Ended(5000) && !Collect(tool, next.id()).running());
}

// 等着取结果的请求，编译一做完就要返回，不能等满。
void TestWakes() {
    Fake fake;
    const Tool quick = fake.Make(kLong);
    Answer answer;
    std::thread caller([&] { answer = Call(quick, kStart); });
    CHECK(WaitFor([&] { return fake.entered == 1; }));
    Sleep(50);
    const auto begin = Clock::now();
    fake.go = true;
    caller.join();
    CHECK(Clock::now() - begin < 2s && answer.content == BuiltJson());
}

void TestFailures() {
    Fake fake;
    fake.finish = Broken;
    const Tool tool = fake.Make(kShort);
    const Answer late = Call(tool, kStart);
    CHECK(late.running());
    fake.go = true;
    CHECK(fake.thread.Ended(5000));
    const Answer collected = Collect(tool, late.id());
    const Answer direct = Call(tool, kStart);  // 及时做完的失败
    for (const Answer& each : {collected, Collect(tool, late.id()).failed ? collected : Answer{}, direct}) {
        CHECK(each.failed && each.text == "编译失败：错误(1): 二");
        CHECK(each.content["ok"] == false && each.content["error"] == "编译失败：错误(1): 二。" && each.content["size"].is_null());
        CHECK(each.content["diagnostics"][0]["line"] == 5 && each.content["diagnostics"][0]["text"] == "a\nb");
        CHECK(each.content["project_path"] == R"(C:\工程.e)" && !each.content.contains("running"));
    }

    // 意外的异常不能让线程带着整个进程退出，照样交给请求。
    fake.finish = [](const compile::Request&) -> compile::Result { throw std::runtime_error("boom"); };
    CHECK(Call(tool, kStart).text == "内部：boom");
    fake.finish = Built;
    CHECK(Call(tool, kStart).content == BuiltJson());
}

// 真正的 compile::Run，只有主线程是假的：很慢，最后派不过去。
void TestRealRun() {
    std::atomic<bool> go = false;
    std::atomic<int> dispatched = 0;
    const compile::Host host = {.on_main_thread = [&](const std::function<void()>&) {
        ++dispatched;
        WaitFor([&] { return go.load(); }, 20s);
        throw std::runtime_error("派不过去");
    }};
    const Tool tool = MakeCompileTool(CompileBackend{
        .prepare = [] { return json(nullptr); },
        .run = [host](const compile::Request& request) { return compile::Run(request, host); },
        .wait = kShort,
    });
    const Answer late = Call(tool, kStart);
    CHECK(late.running() && late.content["project_path"].is_null());
    CHECK(Has(compile::Busy(), "正在编译"));  // 其他工具靠它知道
    go = true;
    CHECK(WaitFor([] { return compile::Busy().empty(); }));
    const Answer done = Collect(tool, late.id());
    CHECK(done.failed && done.text == "派不过去" && done.content["ok"] == false && done.content["target"].is_null());
    CHECK(dispatched == 1);
}

// 和 compile::Run 一样，动手前确认对方还在等，然后占住主线程。
struct OnMainThread {
    std::atomic<int> started = 0;
    std::atomic<int> queued = 0;
    std::atomic<bool> finished = false;  // 编译线程做完了全部工作
    std::atomic<int> brief = 0;          // 开始前先忙几次
    std::function<void()> work = [] {};  // 在主线程执行
    std::chrono::milliseconds after = 0ms;  // 离开主线程后还要做多久
    ThreadWatch thread;

    CompileBackend Backend(MainThread& main_thread, std::chrono::milliseconds wait) {
        return {
            .prepare = [] { return json(R"(C:\工程.e)"); },
            .run =
                [this, &main_thread](const compile::Request& request) {
                    thread.Record();
                    finished = false;
                    compile::Result result;
                    RequestScope::ConfirmNextCall();
                    ++queued;
                    try {
                        main_thread.Call([&] {
                            if (brief > 0) {
                                --brief;
                                throw project::Error(project::Error::Reason::kBusy, "忙", true);
                            }
                            ++started;
                            work();
                            return 0;
                        });
                        Sleep(static_cast<DWORD>(after.count()));
                        result = Built(request);
                    } catch (const MainThreadBusy&) {
                        result.error = "作废";
                    } catch (const MainThreadStopped&) {
                        result.error = "停止";
                    }
                    finished = true;
                    return result;
                },
            .wait = wait,
        };
    }
};

// 请求线程返回以后，它栈上的东西就没有了，编译线程和主线程都不能再用。
void TestRequestScope(HWND window) {
    MainThread main_thread(window, 5s);
    OnMainThread fake;
    std::atomic<bool> connected = true, alive = false;
    std::atomic<int> misused = 0;
    std::optional<Tool> tool;
    // 在另一个线程里像 HttpServer 那样处理一次请求。
    const auto request = [&](Answer& answer, std::atomic<bool>& returned) {
        returned = false;
        alive = true;
        return std::thread([&] {
            {
                const auto is_connected = [&] {
                    misused += !alive;
                    return connected.load();
                };
                const RequestScope scope(is_connected);
                answer = Call(*tool, kStart);
                alive = false;
            }
            returned = true;
        });
    };
    Answer answer;
    std::atomic<bool> returned = false;

    // 排队期间断开：作废，以后也不会执行。
    tool = MakeCompileTool(fake.Backend(main_thread, kLong));
    std::thread gone = request(answer, returned);
    CHECK(WaitFor([&] { return fake.queued == 1; }));
    connected = false;
    CHECK(Pump([&] { return returned.load(); }));
    gone.join();
    Pump([] { return false; }, 100ms);
    CHECK(answer.failed && answer.text == "作废" && fake.started == 0);

    // 开始以后断开：照常做完，请求也没有提前返回。
    connected = true;
    fake.work = [&] {
        connected = false;
        Pump([] { return false; }, 100ms);
    };
    std::thread later = request(answer, returned);
    CHECK(Pump([&] { return returned.load(); }));
    later.join();
    CHECK(!answer.failed && !answer.running() && fake.started == 1);
    fake.work = [] {};

    // 请求先返回，主线程后来才有空，或者还要再试几次：照常编译，不再去问已经返回的请求。
    tool = MakeCompileTool(fake.Backend(main_thread, kShort));
    for (const int brief : {0, 3}) {
        connected = true;
        fake.brief = brief;
        const int before = fake.started;
        std::thread left = request(answer, returned);
        left.join();  // 主线程这时不处理消息
        CHECK(answer.running() && fake.started == before);
        connected = false;
        CHECK(Pump([&] { return fake.finished && fake.started == before + 1; }));
        CHECK(fake.thread.Ended(5000));
        const Answer done = Collect(*tool, answer.id());
        CHECK(!done.failed && done.content == BuiltJson());
    }
    CHECK(misused == 0);
    tool.reset();  // 必须比 main_thread 先销毁
}

Reply Send(int port, const json& arguments) {
    const json body = {{"jsonrpc", "2.0"}, {"id", 1}, {"method", "tools/call"}, {"params", {{"name", "compile"}, {"arguments", arguments}}}};
    return Post(port, body.dump(), "MCP-Protocol-Version: 2025-06-18\r\n");
}

bool StartAndWait(McpService& service) {
    service.Start();
    while (service.Status().state == ServiceStatus::State::kStarting) Sleep(1);
    return service.Status().state == ServiceStatus::State::kRunning;
}

// 用户在编译的不同阶段取消“允许 AI 工具连接”。关闭 IDE 走的是同一条路。
void TestService(HWND window) {
    using State = ServiceStatus::State;
    Background background;
    OnMainThread fake;
    std::chrono::milliseconds wait = kShort;
    McpService service(window, background, [&](MainThread& main_thread) {
        return std::vector{MakeCompileTool(fake.Backend(main_thread, wait))};
    }, [] { return false; });
    json reply;
    const auto stopped = [&] { return service.Status().state == State::kStopped; };
    // 发出编译请求，等主线程开始执行 work。
    const auto compile = [&](std::function<void()> work, auto until) {
        CHECK(StartAndWait(service));
        const int port = service.Status().port;
        reply = nullptr;
        fake.finished = false;
        fake.work = std::move(work);
        std::thread client([&, port] { reply = Send(port, kStart).Json(); });
        CHECK(Pump(until));
        client.join();
    };
    // 编译处理消息时，用户点了设置页面。这时不能停，要等做完。
    const auto stop_inside = [&] {
        Sleep(200);  // 等短的那种情况里，请求这时已经返回
        service.Stop();
        CHECK(service.busy() && service.Status().state == State::kRunning);
    };

    for (const auto each : {std::chrono::milliseconds(kShort), std::chrono::milliseconds(kLong)}) {
        wait = each;
        fake.after = 100ms;  // 主线程已经空出来，编译线程还在收尾
        const auto begin = Clock::now();
        compile(stop_inside, stopped);
        CHECK(Clock::now() - begin < 5s);
        CHECK(fake.finished && fake.thread.Ended(0));  // 服务销毁之前线程已经结束
        // 停止时还没返回的请求会直接断开，不一定收得到结果。
        CHECK(each == kLong || reply["result"]["structuredContent"]["running"] == true);
        fake.after = 0ms;
    }

    // 做完之前又允许了：不停，结果还能取。
    wait = kShort;
    std::string id;
    compile([&] { stop_inside(); service.Start(); }, [&] { return fake.finished.load(); });
    CHECK(service.Status().state == State::kRunning);
    id = reply["result"]["structuredContent"]["compile_id"];
    CHECK(Send(service.Status().port, {{"compile_id", id}}).Json()["result"]["structuredContent"] == BuiltJson());

    // 还在排队：立即作废，不用等主线程。
    const int before = fake.started, queued = fake.queued;
    const int port = service.Status().port;
    for (const auto each : {std::chrono::milliseconds(kLong), std::chrono::milliseconds(kShort)}) {
        service.Stop();
        wait = each;
        CHECK(StartAndWait(service));
        const int now = fake.queued;
        std::thread client([&] { reply = Send(port, kStart).Json(); });
        CHECK(WaitFor([&] { return fake.queued == now + 1; }));
        if (each == kShort) client.join();  // 请求已经返回，只剩编译线程在等
        Sleep(20);
        const auto begin = Clock::now();
        service.Stop();
        CHECK(Clock::now() - begin < 2s && stopped() && fake.finished && fake.thread.Ended(0));
        if (client.joinable()) client.join();
    }
    Pump([] { return false; }, 100ms);
    CHECK(fake.started == before && fake.queued == queued + 2);

    // 停过以后，旧编号说得清楚。
    CHECK(StartAndWait(service));
    const json old = Send(service.Status().port, {{"compile_id", id}}).Json()["result"];
    CHECK(old["isError"] == true && Has(old["content"][0]["text"], "没有这个 compile_id"));

    // 真的断开连接。开始之后断开：编译照常，编号可以从“正在编译”的说明里得到。
    service.Stop();
    wait = kLong;
    CHECK(StartAndWait(service));
    const auto send_only = [&] {
        const std::string body = json{{"jsonrpc", "2.0"}, {"id", 1}, {"method", "tools/call"}, {"params", {{"name", "compile"}, {"arguments", kStart}}}}.dump();
        const std::string text = "POST /mcp HTTP/1.1\r\nHost: 127.0.0.1:" + std::to_string(port) +
                                 "\r\nContent-Type: application/json\r\nMCP-Protocol-Version: 2025-06-18\r\nContent-Length: " +
                                 std::to_string(body.size()) + "\r\n\r\n" + body;
        const SOCKET socket = Connect(service.Status().port);
        send(socket, text.data(), static_cast<int>(text.size()), 0);
        return socket;
    };
    SOCKET socket = INVALID_SOCKET;
    std::string busy;
    fake.work = [&] {
        closesocket(socket);
        busy = Send(service.Status().port, kStart).Json()["result"]["content"][0]["text"];
    };
    int runs = fake.started;
    socket = send_only();
    CHECK(Pump([&] { return fake.started == runs + 1 && fake.finished; }));
    const std::size_t at = busy.find(std::to_string(GetCurrentProcessId()) + "-");
    CHECK(Has(busy, "正在编译") && at != std::string::npos);
    id = busy.substr(at, busy.find("。", at) - at);
    CHECK(Send(service.Status().port, {{"compile_id", id}}).Json()["result"]["structuredContent"] == BuiltJson());

    // 开始之前断开：作废。
    fake.work = [] {};
    runs = fake.started;
    const int waiting = fake.queued;
    socket = send_only();
    CHECK(WaitFor([&] { return fake.queued == waiting + 1; }));
    closesocket(socket);
    Sleep(50);
    CHECK(Pump([&] { return fake.finished.load(); }) && fake.started == runs);
    service.Stop();
    CHECK(stopped() && fake.thread.Ended(0));
}

// 同时静态编译时，每个链接器用自己的临时目录。
void TestLinker() {
    const std::string output = R"(D:\输出 目录\~elinker.12\a b.exe)";
    // 原始字符串不能写在 CHECK 里：宏把它变成文字时，14.44 工具集会把里面的 \l 当成转义。
    const std::string linker = R"("C:\link.exe" "a.obj" /nologo /out:")" + output + '"';
    const std::string other_output = R"("C:\link.exe" "a.obj" /out:"D:\other.exe")";
    const std::string other_program = R"("C:\tools\echo.exe" ")" + output + '"';
    CHECK(compile::IsLinker(linker, output));
    CHECK(!compile::IsLinker(other_output, output));
    CHECK(!compile::IsLinker(other_program, output));

    SetEnvironmentVariableW(L"ELINKER_TEST", L"原样");
    SetEnvironmentVariableW(L"TEMPLATE", L"也原样");
    wchar_t before[MAX_PATH + 1], after[MAX_PATH + 1];
    GetTempPathW(MAX_PATH + 1, before);
    std::wstring block = compile::LinkerEnvironment(ToGbk(LR"(D:\输出 目录\~elinker.12\a b.exe)"));
    CHECK(!compile::LinkerEnvironment("D:\\" + std::string(244, 'x') + "\\a.exe").empty());
    CHECK(compile::LinkerEnvironment("D:\\" + std::string(245, 'x') + "\\a.exe").empty());
    GetTempPathW(MAX_PATH + 1, after);
    CHECK(std::wstring_view(before) == after);  // 自己的不变
    // 交给真正的子进程，看它收到什么。
    wchar_t command[] = LR"(cmd.exe /d /c if "%TEMP%|%TMP%|%ELINKER_TEST%|%TEMPLATE%"=="D:\输出 目录\~elinker.12|D:\输出 目录\~elinker.12|原样|也原样" exit 7)";
    STARTUPINFOW startup{.cb = sizeof(startup)};
    PROCESS_INFORMATION child{};
    CHECK(CreateProcessW(nullptr, command, nullptr, nullptr, FALSE, CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT, block.data(),
                         nullptr, &startup, &child));
    WaitForSingleObject(child.hProcess, 10'000);
    DWORD code = 0;
    GetExitCodeProcess(child.hProcess, &code);
    CHECK(code == 7);
    CloseHandle(child.hThread);
    CloseHandle(child.hProcess);
}

// 链接期间别人不能改写静态库，但可以读。
void TestHeldLibraries(const std::filesystem::path& folder) {
    const std::wstring library = (folder / L"静态 库.lib").wstring();
    const std::wstring output = (folder / L"a.exe").wstring();
    const auto open = [](const std::wstring& path, DWORD access, DWORD share, DWORD mode) {
        const HANDLE file = CreateFileW(path.c_str(), access, share, nullptr, mode, 0, nullptr);
        return file == INVALID_HANDLE_VALUE ? nullptr : file;
    };
    const auto can = [&](const std::wstring& path, DWORD access, DWORD share) {
        const HANDLE file = open(path, access, share, OPEN_EXISTING);
        return file && CloseHandle(file);
    };
    const std::string command = ToGbk(L"\"C:\\link.exe\" \"" + library + L"\" kernel32.lib \"C:\\没有\\b.lib\" /LIBPATH:\"" +
                                      folder.wstring() + L"\" /out:\"" + output + L"\"");
    const HANDLE writer = open(library, GENERIC_WRITE, 0, CREATE_ALWAYS);  // 别人正在写
    CloseHandle(open(output, GENERIC_WRITE, 0, CREATE_ALWAYS));
    CHECK(writer != nullptr);
    std::thread later([writer] {
        Sleep(100);
        CloseHandle(writer);
    });
    {
        compile::HeldLibraries held;
        const auto begin = Clock::now();
        held.Hold(command);
        CHECK(Clock::now() - begin >= 80ms && Clock::now() - begin < 1500ms);
        CHECK(!can(library, GENERIC_WRITE, 0));
        CHECK(can(library, GENERIC_READ, FILE_SHARE_READ));
        CHECK(can(output, GENERIC_WRITE, 0));
    }
    later.join();
    CHECK(can(library, GENERIC_WRITE, 0));
}

}  // namespace

int main() {
    const TestData data;
    const WinsockScope winsock;
    SetConsoleOutputCP(CP_UTF8);
    const HWND window = CreateWindowW(L"STATIC", L"", WS_OVERLAPPEDWINDOW, 0, 0, 0, 0, nullptr, nullptr, nullptr, nullptr);
    TestLinker();
    TestHeldLibraries(data.path);
    TestArguments();
    TestInTime();
    TestLate();
    TestWakes();
    TestFailures();
    TestRealRun();
    TestRequestScope(window);
    TestService(window);
    return Failures();
}
