// 开着几个 IDE 时，请求由谁处理：选工程、转发、同一个工程开了两次、同时处理。
// 每个子进程代替一个 IDE，各跑一个完整的 McpService，工具是假的。不需要易语言。
#include "http_client.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <fstream>
#include <iostream>
#include <memory>
#include <optional>
#include <thread>
#include <vector>

#include "arguments.h"
#include "background.h"
#include "compile/output_file.h"
#include "compile_tool.h"
#include "ide_child.h"
#include "mcp_service.h"
#include "text.h"

using namespace std::chrono_literals;
using nlohmann::json;

namespace {

// ---------------------------------------------------------------- 子进程

// ms 是占住主线程多久，wait 是只占住处理请求的线程多久。
constexpr char kSchema[] = R"({"type":"object","additionalProperties":false,"properties":{
    "ms":{"type":"integer","minimum":0,"maximum":100000},"wait":{"type":"integer","minimum":0,"maximum":100000},
    "dry_run":{"type":"boolean"}}})";

// 装成系统没有给出窗口列表。
std::atomic<bool> g_no_list = false;
decltype(&EnumChildWindows) g_enum_windows = EnumChildWindows;

BOOL WINAPI FailingEnumChildWindows(HWND parent, WNDENUMPROC visit, LPARAM argument) {
    return g_no_list ? FALSE : g_enum_windows(parent, visit, argument);
}

int RunIde() {
    DetourTransactionBegin();
    DetourAttach(&g_enum_windows, FailingEnumChildWindows);
    DetourTransactionCommit();
    DropPrivileges();
    const HWND window = CreateWindowW(L"STATIC", L"易语言 5.95", WS_OVERLAPPEDWINDOW, 0, 0, 0, 0, nullptr, nullptr, nullptr, nullptr);
    std::atomic<bool> building = false;
    std::atomic<int> writes = 0;
    Background background;
    McpService service(window, background, [&](MainThread& main_thread) {
        const auto busy = [&main_thread](const json& arguments) {
            Sleep(arguments.value("wait", 0));
            main_thread.Call([&] { return Sleep(arguments.value("ms", 0)), true; });
        };
        const auto tool = [](const char* name, bool read_only, auto call) {
            return Tool{name, "", "", std::move(call), ParseJson(kSchema), read_only};
        };
        const auto change = [&, busy](int port, const json& arguments) {
            try {
                busy(arguments);
                if (!arguments.value("dry_run", false)) {
                    RequestScope::ConfirmNextCall();
                    main_thread.Call([&] { return ++writes; });
                }
            } catch (const MainThreadBusy&) {
                throw ToolError("busy");
            } catch (const MainThreadStopped&) {
                throw ToolError("stopped");
            }
            return json{{"pid", GetCurrentProcessId()}, {"port", port}};
        };
        const auto read = [busy](int port, const json& arguments) {
            busy(arguments);
            return json{{"pid", GetCurrentProcessId()}, {"port", port}};
        };
        CompileBackend backend;
        backend.prepare = [] { return json("project"); };
        backend.run = [&main_thread](const compile::Request& request) {
            compile::Result result;
            result.target = compile::Target::kWinExe;
            try {
                const compile::OutputFile file(request.output_path, result.target);
                main_thread.Call([] { return Sleep(1500), true; });
                result.ok = true;
                result.output_path = file.path();
            } catch (const std::exception& error) {
                result.error = error.what();
            }
            return result;
        };
        backend.wait = 300ms;
        return std::vector<Tool>{tool("get_current_eide_info", true, read), tool("read_page", true, read),
                                 tool("edit_page", false, change), tool("save_project", false, change),
                                 MakeCompileTool(backend)};
    }, [&] { return building.load(); });
    service.Start();

    const DWORD main_thread = GetCurrentThreadId();
    MSG message;
    PeekMessageW(&message, nullptr, 0, 0, PM_NOREMOVE);
    std::cout << "ok" << std::endl;
    std::thread([main_thread] {
        for (std::string line; std::getline(std::cin, line);) {
            PostThreadMessageW(main_thread, WM_APP, 0, reinterpret_cast<LPARAM>(new std::string(line)));
        }
        PostThreadMessageW(main_thread, WM_QUIT, 0, 0);
    }).detach();
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        if (message.hwnd || message.message != WM_APP) {
            DispatchMessageW(&message);
            continue;
        }
        const std::unique_ptr<std::string> line(reinterpret_cast<std::string*>(message.lParam));
        const auto start = Clock::now();
        switch (line->empty() ? '\0' : line->front()) {
            case 'b': building = true; break;
            case 'i': building = false; break;
            case 'n': g_no_list = true; break;
            case 'l': g_no_list = false; break;
            case 's': service.Stop(); break;
            case 'r': service.Start(); break;
            case 't': SetWindowTextW(window, FromUtf8(line->substr(1)).c_str()); break;
            case 'w': std::cout << writes << std::endl; continue;
            default: break;
        }
        std::cout << Milliseconds(Clock::now() - start) << std::endl;
    }
    return 0;
}

// ---------------------------------------------------------------- 控制端

struct Answer {
    int status = 0;
    bool failed = true;
    std::string text;  // 失败的说明
    json content = json::object();

    DWORD pid() const {
        const DWORD id = content.is_object() ? content.value("pid", 0u) : 0;
        if (id == 0) std::printf("     %d %s\n", status, text.c_str());
        return id;
    }
    bool Refused(const char* part) const {
        const bool refused = status == 200 && failed && text.find(part) != std::string::npos;
        if (!refused) std::printf("     %d %s %s\n", status, text.c_str(), content.dump().c_str());
        return refused;
    }
    // 失败时附带的列表里有几个。
    std::size_t Listed() const { return content.is_object() && content.contains("ides") ? content["ides"].size() : 0; }
};

std::string Request(const std::string& tool, const json& arguments) {
    return json{{"jsonrpc", "2.0"}, {"id", 7}, {"method", "tools/call"},
                {"params", {{"name", tool}, {"arguments", arguments},
                            {"_meta", {{"io.modelcontextprotocol/protocolVersion", "2026-07-28"},
                                       {"io.modelcontextprotocol/clientCapabilities", json::object()}}}}}}.dump();
}

std::string Headers(const std::string& tool) {
    return "MCP-Protocol-Version: 2026-07-28\r\nMcp-Method: tools/call\r\nMcp-Name: " + tool + "\r\n";
}

Answer Use(int port, const std::string& tool, const json& arguments = json::object()) {
    const Reply reply = Post(port, Request(tool, arguments), Headers(tool));
    Answer answer{reply.status};
    const json body = reply.Json();
    if (!body.is_object() || body.value("id", 0) != 7 || !body.contains("result")) {
        std::printf("     %s %s: %d %s\n", tool.c_str(), arguments.dump().c_str(), reply.status, reply.body.c_str());
        return answer;
    }
    const json& result = body["result"];
    answer.failed = result.value("isError", true);
    answer.content = result.value("structuredContent", json::object());
    answer.text = answer.content.empty() ? result["content"][0].value("text", "") : answer.content.value("error", json("")).dump();
    return answer;
}

int Gateway() {
    return instances::SharedPort();
}

using Children = std::vector<std::unique_ptr<Child>>;

// 等它登记，并且接上网关端口：从那里能找到它自己。
bool WaitForStart(const Child& child) {
    const auto deadline = Clock::now() + 5s;
    while (Clock::now() < deadline) {
        const int port = child.port();
        if (port != 0 && Use(port, "get_current_eide_info").content.value("gateway_port", json()) == Gateway()) return true;
        Sleep(5);
    }
    return false;
}

// 列表或者拒绝里的每一项，都有一个 project，照抄它能找到、也只会找到这一个。
bool CanCopy(const Answer& answer) {
    for (const json& item : answer.content["ides"]) {
        const std::string project = item.value("project", "");
        if (project.empty() || Use(Gateway(), "read_page", {{"project", project}}).pid() != item["pid"]) {
            std::printf("     cannot copy %s\n", item.dump().c_str());
            return false;
        }
    }
    return answer.Listed() > 0;
}

class Projects {
public:
    explicit Projects(const std::filesystem::path& folder, const wchar_t* name = L"工程") : folder_(folder / name) {
        std::filesystem::create_directories(folder_ / L"另一个");
    }
    std::filesystem::path Create(const std::filesystem::path& name) const {
        std::ofstream(folder_ / name) << "e";
        return folder_ / name;
    }
    // 指向同一个文件夹的另一种写法。
    std::filesystem::path OtherSpelling() const {
        std::filesystem::path link = folder_;
        link += L"-link";
        const std::wstring command = L"mklink /J \"" + link.wstring() + L"\" \"" + folder_.wstring() + L"\" >nul 2>nul";
        _wsystem(command.c_str());
        return link;
    }

private:
    const std::filesystem::path folder_;
};

std::string Text(const std::filesystem::path& path) {
    return ToUtf8(path.wstring());
}

void Open(const Child& ide, const std::filesystem::path& path) {
    ide.Do("t" + ToUtf8(path.stem().wstring()) + " - " + Text(path) + " [默认] - Windows窗口程序 - [_启动窗口]");
}

// 每个打开一个工程，都能用了才返回。
Children StartIdes(const std::vector<std::filesystem::path>& projects) {
    Children ides;
    for (const auto& project : projects) {
        ides.push_back(std::make_unique<Child>());
        CHECK(WaitForStart(*ides.back()));
        if (!project.empty()) Open(*ides.back(), project);
    }
    return ides;
}

// 在别的线程调用，结果以后再取。
class Later {
public:
    Later(int port, std::string tool, json arguments)
        : thread_([=, this] {
              const auto start = Clock::now();
              answer_ = Use(port, tool, arguments);
              seconds_ = Milliseconds(Clock::now() - start) / 1000;
          }) {}
    ~Later() { Get(); }
    const Answer& Get() {
        if (thread_.joinable()) thread_.join();
        return answer_;
    }
    double seconds() const { return seconds_; }

private:
    Answer answer_;
    double seconds_ = 0;
    std::thread thread_;
};

double Median(std::vector<double> times) {
    std::ranges::sort(times);
    return times[times.size() / 2];
}

std::vector<double> Measure(int port, const json& arguments, DWORD expected) {
    std::vector<double> times;
    int wrong = 0;
    for (int i = 0; i < 300; ++i) {
        const auto start = Clock::now();
        WSASetLastError(0);
        const Answer answer = Use(port, "read_page", arguments);
        const int error = WSAGetLastError();
        times.push_back(Milliseconds(Clock::now() - start));
        const DWORD pid = answer.content.is_object() ? answer.content.value("pid", 0u) : 0;
        if (pid == expected) continue;
        // 分清是转给了别的工程，还是没拿到结果：status 0 是连不上或没收到响应，pid 0 是被拒绝或出错。
        ++wrong;
        std::printf("     request %d to port %d %s: status %d, socket error %d, %.0f ms, pid %lu (expected %lu) %s %s\n", i, port,
                    arguments.dump().c_str(), answer.status, error, times.back(), pid, expected, answer.text.c_str(),
                    answer.content.dump().c_str());
        for (const instances::Instance& each : instances::List()) {
            if (each.process_id != pid && each.process_id != expected) continue;
            std::printf("     %s: pid %lu port %d %s\n", each.process_id == expected ? "expected" : "WRONG PROJECT", each.process_id,
                        each.port, ToUtf8(instances::WindowTitle(each.ide_window)).c_str());
        }
    }
    CHECK(wrong == 0);
    return times;
}

// 只开一个：可以不填 project，填了就要对上。
void TestSingle(const Projects& projects) {
    const auto path = projects.Create(L"Bot 甲.e");
    const Children ides = StartIdes({path});
    const Child& ide = *ides[0];
    const std::string pid = std::to_string(ide.id());
    for (const int port : {Gateway(), ide.port()}) {
        CHECK(Use(port, "read_page").pid() == ide.id());
        std::string slashes = Text(path);
        std::ranges::replace(slashes, '\\', '/');
        for (const std::string& project : {Text(path), slashes, std::string("Bot 甲.e"), std::string("bot 甲"), Text(path) + "@" + pid,
                                           slashes + "@" + pid}) {
            CHECK(Use(port, "read_page", {{"project", project}}).pid() == ide.id());
        }
        for (const std::string& project : {std::string("乙"), std::string("Bot"), std::string("D:\\没有.e"), std::string("工程\\Bot 甲.e"),
                                           std::string("99999999"), Text(path) + "@99999999", Text(path) + "@", "D:\\没有.e@" + pid}) {
            const Answer answer = Use(port, "edit_page", {{"project", project}});
            CHECK(answer.Refused("没有执行") && answer.Listed() == 1);
            CHECK(answer.content["ides"][0]["project"] == Text(path));
        }
        // 工程有路径时，进程号说明不了是哪个工程：用户可能已经换过了。
        for (const char* tool : {"edit_page", "read_page", "get_current_eide_info"}) {
            const Answer answer = Use(port, tool, {{"project", pid}});
            CHECK(answer.Refused("不接受单独的进程号") && answer.Refused("没有执行") && CanCopy(answer));
        }
        const Answer info = Use(port, "get_current_eide_info");
        CHECK(info.pid() == ide.id() && info.content["port"] == ide.port() && info.content["gateway_port"] == Gateway());
    }
    CHECK(ide.Do("w") == 0);
    CHECK(!Use(Gateway(), "edit_page").content.contains("same_project_note"));
    const json changed = {{"project", Text(path)}, {"ms", 500}};
    // 从选好工程到动手之间，用户换了工程。
    Later write(Gateway(), "edit_page", changed);
    Sleep(200);
    Open(ide, projects.Create(L"丙.e"));
    CHECK(write.Get().Refused("换了工程") && ide.Do("w") == 1);
    for (const int port : {Gateway(), ide.port()}) {
        // 路径加进程号也一样。
        Open(ide, path);
        Later by_both(port, "edit_page", {{"project", Text(path) + "@" + pid}, {"ms", 500}});
        Sleep(200);
        Open(ide, projects.Create(L"丙.e"));
        CHECK(by_both.Get().Refused("换了工程") && ide.Do("w") == 1);
        // 没保存过的工程用进程号指定，动手之前换成了有路径的。
        ide.Do("t易语言 5.95 - Windows窗口程序 - [_启动窗口]");
        CHECK(Use(port, "read_page", {{"project", pid}}).pid() == ide.id());
        Later unsaved(port, "edit_page", {{"project", pid}, {"ms", 500}});
        Sleep(200);
        Open(ide, path);
        CHECK(unsaved.Get().Refused("换了工程") && ide.Do("w") == 1);
        CHECK(Use(port, "edit_page", {{"project", pid}}).Refused("不接受单独的进程号") && ide.Do("w") == 1);
    }
    // 没保存过的，只是切换了页面，照常执行。
    ide.Do("t易语言 5.95 - Windows窗口程序 - [_启动窗口]");
    Later unsaved(Gateway(), "edit_page", {{"project", pid}, {"ms", 500}});
    Sleep(200);
    ide.Do("t易语言 5.95 - Windows窗口程序 - [程序集: 程序集1]");
    CHECK(unsaved.Get().pid() == ide.id() && ide.Do("w") == 2);
}

// 几个不同的工程。
void TestChoose(const Projects& projects) {
    const auto a = projects.Create(L"甲.e"), b = projects.Create(L"乙.e"), number = projects.Create(L"123.e");
    Children ides = StartIdes({a, b, number, {}});
    const int gateway = Gateway();
    for (int i = 0; i < 5; ++i) {
        Answer answer = Use(gateway, "edit_page");
        CHECK(answer.Refused("没有说明操作哪一个") && answer.Listed() == 4);
        answer = Use(gateway, "edit_page", {{"project", "丁"}});
        CHECK(answer.Refused("没有打开 project 指定的工程") && answer.Listed() == 4);
        CHECK(Use(gateway, "edit_page", {{"project", "123"}}).Refused("要带上 .e"));
    }
    for (int i = 0; i < 3; ++i) {  // 照抄进程号，那个 IDE 里开着的可能已经是别的工程
        const Answer answer = Use(gateway, "edit_page", {{"project", std::to_string(ides[static_cast<std::size_t>(i)]->id())}});
        CHECK(answer.Refused("不接受单独的进程号") && answer.Listed() == 4 && CanCopy(answer));
    }
    const Answer all = Use(gateway, "get_current_eide_info");
    CHECK(!all.failed && all.Listed() == 4 && all.content["gateway_port"] == gateway && CanCopy(all));
    int right = 0;
    for (const json& item : all.content["ides"]) {
        const auto ide = std::ranges::find(ides, item["pid"].get<DWORD>(), [](const auto& each) { return each->id(); });
        const std::size_t index = static_cast<std::size_t>(ide - ides.begin());
        right += index < 4 && item["port"] == (*ide)->port() && item["state"] == "idle" && !item.contains("same_project_pids") &&
                 (index == 3 ? item["project_path"].is_null() && item["window_title"] == "易语言 5.95" &&
                                   item["project"] == std::to_string(ides[3]->id())
                             : item["project_path"] == Text(std::vector{a, b, number}[index]) && item["project"] == item["project_path"]);
    }
    CHECK(right == 4);

    // 不管哪一个接到，都由指定的那个执行。让其中一个先让开，确保有转发的。
    ides[0]->Do("b");
    for (int i = 0; i < 5; ++i) {
        CHECK(Use(gateway, "read_page", {{"project", "甲"}}).pid() == ides[0]->id());
        CHECK(Use(gateway, "read_page", {{"project", Text(b)}}).pid() == ides[1]->id());
        CHECK(Use(gateway, "read_page", {{"project", "123.E"}}).pid() == ides[2]->id());
        CHECK(Use(gateway, "read_page", {{"project", std::to_string(ides[3]->id())}}).pid() == ides[3]->id());
        const Answer info = Use(gateway, "get_current_eide_info", {{"project", "甲"}});
        CHECK(info.pid() == ides[0]->id() && info.content["port"] == ides[0]->port() && info.content["gateway_port"] == gateway);
    }
    // 旧版协议也一样能转发。
    const Reply legacy = Post(gateway, R"({"jsonrpc":"2.0","id":"x","method":"tools/call","params":{"name":"read_page","arguments":{"project":"甲"}}})",
                              "MCP-Protocol-Version: 2025-11-25\r\n");
    CHECK(legacy.Json()["result"]["structuredContent"]["pid"] == ides[0]->id() && legacy.Json()["id"] == "x");

    // 自己的端口固定是自己，不转发。
    const Answer other = Use(ides[0]->port(), "edit_page", {{"project", "乙"}});
    CHECK(other.Refused("只能操作这一个易语言") && other.Listed() == 4);
    CHECK(Use(ides[0]->port(), "read_page").pid() == ides[0]->id());
    CHECK(Use(ides[0]->port(), "get_current_eide_info").pid() == ides[0]->id());
    for (const auto& ide : ides) CHECK(ide->Do("w") == 0);

    // 转发一次多用多少时间。
    const double direct = Median(Measure(ides[0]->port(), json::object(), ides[0]->id()));
    const double forwarded = Median(Measure(gateway, {{"project", "甲"}}, ides[0]->id()));
    const double local = Median(Measure(ides[0]->port(), {{"project", "甲"}}, ides[0]->id()));
    std::printf("     median: own port %.2f ms, own port with project %.2f ms, forwarded %.2f ms\n", direct, local, forwarded);
    CHECK(forwarded < 10);
}

// 同名的两个文件；同一个文件用两种写法开了两次。
void TestDuplicates(const Projects& projects) {
    const auto a = projects.Create(L"甲.e"), other = projects.Create(L"另一个\\甲.e");
    const int gateway = Gateway();
    {
        const Children ides = StartIdes({a, other});
        for (int i = 0; i < 4; ++i) {
            const Answer answer = Use(gateway, "edit_page", {{"project", "甲"}});
            CHECK(answer.Refused("请写完整路径") && answer.Listed() == 2 && CanCopy(answer));
            CHECK(Use(gateway, "read_page", {{"project", Text(other)}}).pid() == ides[1]->id());
        }
        CHECK(!Use(gateway, "edit_page", {{"project", Text(a)}}).content.contains("same_project_note"));
    }
    const auto spelled = projects.OtherSpelling() / L"甲.e";
    CHECK(std::filesystem::exists(spelled));
    Children ides = StartIdes({a, spelled});
    for (const std::string& project : {std::string("甲"), Text(a), Text(spelled)}) {
        const Answer answer = Use(gateway, "edit_page", {{"project", project}});
        CHECK(answer.Refused("同一个工程开在几个易语言里") && answer.Listed() == 2);
        CHECK(answer.content["ides"][0]["same_project_pids"] == json::array({answer.content["ides"][1]["pid"]}));
        CHECK(CanCopy(answer));
        for (const json& item : answer.content["ides"]) {
            CHECK(item["project"] == item["project_path"].get<std::string>() + "@" + std::to_string(item["pid"].get<DWORD>()));
        }
    }
    const std::string first = std::to_string(ides[0]->id()), second_pid = std::to_string(ides[1]->id());
    for (const std::string& pid : {first, second_pid}) {
        const Answer answer = Use(gateway, "edit_page", {{"project", pid}});
        CHECK(answer.Refused("不接受单独的进程号") && CanCopy(answer));
    }
    CHECK(Use(gateway, "edit_page", {{"project", Text(a) + "@99999999"}}).Refused("没有打开 project 指定的工程"));
    // 路径用哪种写法都行，由进程号决定是哪一个。
    for (const auto& path : {a, spelled}) {
        for (const auto& ide : ides) {
            CHECK(Use(gateway, "read_page", {{"project", Text(path) + "@" + std::to_string(ide->id())}}).pid() == ide->id());
        }
    }
    const std::string second = Text(spelled) + "@" + second_pid;
    for (int i = 0; i < 4; ++i) {
        const Answer write = Use(gateway, "edit_page", {{"project", second}});
        CHECK(write.pid() == ides[1]->id() && write.content.value("same_project_note", "").find(first) != std::string::npos);
        const Answer save = Use(gateway, "save_project", {{"project", second}});
        CHECK(save.Refused("没有保存") && save.Listed() == 2);
    }
    CHECK(!Use(gateway, "read_page", {{"project", second}}).content.contains("same_project_note"));
    CHECK(!Use(gateway, "edit_page", {{"project", second}, {"dry_run", true}}).content.contains("same_project_note"));
    CHECK(Use(ides[0]->port(), "save_project").Refused("没有保存"));
    CHECK(ides[0]->Do("w") == 0 && ides[1]->Do("w") == 4);
    ides.erase(ides.begin());
    CHECK(Use(gateway, "save_project").pid() == ides[0]->id() && ides[0]->Do("w") == 5);
    CHECK(Use(gateway, "save_project", {{"project", second}}).pid() == ides[0]->id() && ides[0]->Do("w") == 6);
}

// 接到请求的 IDE 查不到打开了哪些：不能当成只开着一个就写，也不能当成没有重名的。
void TestNoList(const Projects& projects) {
    const auto a = projects.Create(L"甲.e"), other = projects.Create(L"另一个\\甲.e");
    const Children ides = StartIdes({a, other});
    for (const auto& ide : ides) ide->Do("n");
    for (const auto& ide : ides) {
        for (const auto& each : ides) each->Do(each == ide ? "i" : "b");  // 轮流由每一个接
        for (const json& arguments : {json::object(), json{{"project", "甲"}}, json{{"project", Text(a)}}}) {
            for (const char* tool : {"edit_page", "read_page", "save_project", "get_current_eide_info"}) {
                CHECK(Use(Gateway(), tool, arguments).Refused("查不到现在打开了哪些易语言"));
            }
        }
        CHECK(Use(ide->port(), "save_project").Refused("查不到现在打开了哪些易语言"));  // 可能还开在别的 IDE 里
        CHECK(Use(ide->port(), "read_page").pid() == ide->id());                          // 用不着列表
    }
    CHECK(ides[0]->Do("w") == 0 && ides[1]->Do("w") == 0);
    for (const auto& ide : ides) ide->Do("l");
    CHECK(Use(Gateway(), "edit_page").Refused("没有说明操作哪一个"));
    CHECK(Use(Gateway(), "edit_page", {{"project", Text(other)}}).pid() == ides[1]->id() && ides[1]->Do("w") == 1);
}

// 文件名和文件夹名里本来就有 @，末尾的“@数字”才是进程号。
void TestAtSign(const Projects& projects) {
    std::filesystem::create_directories(projects.Create(L"占位").parent_path() / L"目录@34");
    const auto a = projects.Create(L"甲@12.e"), folder = projects.Create(L"目录@34\\乙.e"), bare = projects.Create(L"没有后缀@56");
    const int gateway = Gateway();
    const Children ides = StartIdes({a, folder, bare});
    const Answer all = Use(gateway, "get_current_eide_info");
    CHECK(all.Listed() == 3 && CanCopy(all));
    const std::vector paths{a, folder, bare};
    for (std::size_t i = 0; i < 3; ++i) {
        CHECK(Use(gateway, "read_page", {{"project", Text(paths[i])}}).pid() == ides[i]->id());
        CHECK(Use(gateway, "read_page", {{"project", Text(paths[i]) + "@" + std::to_string(ides[i]->id())}}).pid() == ides[i]->id());
        CHECK(Use(gateway, "read_page", {{"project", Text(paths[i]) + "@" + std::to_string(ides[(i + 1) % 3]->id())}})
                  .Refused("没有打开 project 指定的工程"));
    }
    CHECK(Use(gateway, "read_page", {{"project", "甲@12"}}).pid() == ides[0]->id());
    const Children again = StartIdes({projects.OtherSpelling() / L"甲@12.e"});
    const Answer twice = Use(gateway, "edit_page", {{"project", Text(a)}});
    CHECK(twice.Refused("同一个工程开在几个易语言里") && twice.Listed() == 2 && CanCopy(twice));
}

// 停止服务以后，原来的端口被另一个 IDE 用了；重新开始时，刚登记完就接上了网关。
// 这时从网关接到的请求，不能把用着原来那个端口的 IDE 当成自己。
void TestMovedPort(const Projects& projects) {
    const auto a = projects.Create(L"甲.e"), b = projects.Create(L"乙.e");
    const Child first(L"--slow-announce 2500");
    CHECK(WaitForStart(first));
    Open(first, a);
    const int port = first.port();
    first.Do("s");
    const Children second = StartIdes({b});
    CHECK(second[0]->port() == port);
    first.Do("r");
    for (int i = 0; i < 400 && first.port() == 0; ++i) Sleep(5);
    CHECK(first.port() != 0 && first.port() != port);
    const Children third = StartIdes({projects.Create(L"丙.e")});  // 它加入以后通知 first
    second[0]->Do("b");
    third[0]->Do("b");  // 都让开，由 first 接
    int right = 0;
    for (int i = 0; i < 10; ++i) right += Use(Gateway(), "edit_page", {{"project", "乙"}}).pid() == second[0]->id();
    CHECK(right == 10 && first.Do("w") == 0 && second[0]->Do("w") == 10);
    CHECK(WaitForStart(first));
}

// 网关端口被别的程序占着：只有自己的端口，不填 project 就是自己。
void TestNoGateway(const Projects& projects) {
    const SOCKET occupier = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    const sockaddr_in address = Loopback(Gateway());
    CHECK(bind(occupier, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0 && listen(occupier, 1) == 0);
    const Child first, second;
    for (const auto& [ide, name] : {std::pair(&first, L"甲.e"), std::pair(&second, L"乙.e")}) {
        Open(*ide, projects.Create(name));
        for (int i = 0; i < 1000 && ide->port() == 0; ++i) Sleep(5);
        const Answer info = Use(ide->port(), "get_current_eide_info");
        CHECK(info.pid() == ide->id() && info.content["port"] == ide->port() && info.content["gateway_port"].is_null());
    }
    CHECK(Use(first.port(), "edit_page", {{"project", "甲"}}).pid() == first.id());
    CHECK(Use(first.port(), "edit_page", {{"project", "乙"}}).Refused("只能操作这一个易语言"));
    CHECK(first.Do("w") == 1 && second.Do("w") == 0);
    closesocket(occupier);
}

// 四个工程同时处理，互不等待。
void TestParallel(const Projects& projects) {
    std::vector<std::filesystem::path> paths;
    for (const wchar_t* name : {L"一.e", L"二.e", L"三.e", L"四.e"}) paths.push_back(projects.Create(name));
    const Children ides = StartIdes(paths);
    const auto start = Clock::now();
    std::vector<std::unique_ptr<Later>> calls;
    for (const auto& path : paths) {
        calls.push_back(std::make_unique<Later>(Gateway(), "edit_page", json{{"project", Text(path)}, {"ms", 1000}}));
    }
    int right = 0;
    for (std::size_t i = 0; i < calls.size(); ++i) right += calls[i]->Get().pid() == ides[i]->id();
    const double elapsed = Milliseconds(Clock::now() - start);
    std::printf("     4 projects, 1000 ms each: %.0f ms\n", elapsed);
    CHECK(right == 4 && elapsed < 1500);

    // 一个很慢，占不住发给别的请求。
    std::vector<std::unique_ptr<Later>> slow;
    for (int i = 0; i < 6; ++i) slow.push_back(std::make_unique<Later>(Gateway(), "read_page", json{{"project", "一"}, {"wait", 2000}}));
    Sleep(200);
    const double median = Median(Measure(Gateway(), {{"project", "二"}}, ides[1]->id()));
    std::printf("     while another project is slow: median %.2f ms\n", median);
    CHECK(median < 10);
}

// 两个互相转发，数量远远超过线程上限。
void TestFlood(const Projects& projects) {
    const auto a = projects.Create(L"甲.e"), b = projects.Create(L"乙.e");
    const Children ides = StartIdes({a, b});
    const auto start = Clock::now();
    std::atomic<int> failed = 0;
    std::vector<std::thread> clients;
    for (int i = 0; i < 60; ++i) {
        clients.emplace_back([&, i] {
            for (int round = 0; round < 5; ++round) {
                const bool first = (i + round) % 2 == 0;
                const Answer answer = Use(Gateway(), "read_page", {{"project", first ? "甲" : "乙"}, {"wait", 100}});
                if (answer.pid() != ides[first ? 0 : 1]->id()) ++failed;
            }
        });
    }
    Sleep(300);
    const auto joining = Clock::now();
    const Child third;  // 这时也要得到共用的端口
    CHECK(WaitForStart(third));
    std::printf("     third joined in %.0f ms\n", Milliseconds(Clock::now() - joining));
    for (std::thread& client : clients) client.join();
    std::printf("     300 requests of 100 ms from 60 clients: %.0f ms, failed %d\n", Milliseconds(Clock::now() - start), failed.load());
    CHECK(failed == 0);
    const int busy = ThreadCount(ides[0]->id()) - 2;
    // 多开的线程空闲 5 秒后退出，机器忙时会晚一些，最多等 15 秒。
    const auto deadline = Clock::now() + 15s;
    int idle = ThreadCount(ides[0]->id()) - 2;
    while (idle > 4 && Clock::now() < deadline) {
        Sleep(200);
        idle = ThreadCount(ides[0]->id()) - 2;
    }
    std::printf("     service threads: %d after the flood, %d when idle\n", busy, idle);
    // 比只开一个时多 1 个：向别的 IDE 发起不阻塞的连接时，Windows 的网络组件会给进程留一个线程，它一直睡着。
    CHECK(busy <= 18 && idle <= 4);
}

// 转发途中，目标或者转发的那个出了问题，或者 AI 不等了。
void TestInterrupted(const Projects& projects) {
    const auto a = projects.Create(L"甲.e"), b = projects.Create(L"乙.e");
    const int gateway = Gateway();
    Children ides = StartIdes({a, b});
    ides[1]->Do("b");  // 让乙先让开，请求都由甲接到再转给它
    {
        Later write(gateway, "edit_page", {{"project", "乙"}, {"ms", 1500}});
        Sleep(400);
        const double stopping = ides[0]->Do("s");
        std::printf("     stopped in %.0f ms while forwarding\n", stopping);
        CHECK(stopping < 300 && write.Get().status == 0 && write.seconds() < 1);  // 和停止服务时的其他请求一样，直接断开
        Sleep(1500);
        CHECK(ides[1]->Do("w") == 0);  // 没有人要结果了，不执行
        ides[0]->Do("r");
        CHECK(WaitForStart(*ides[0]));
    }
    {
        const std::string body = Request("edit_page", {{"project", "乙"}, {"ms", 1500}});
        const std::string request = "POST /mcp HTTP/1.1\r\nHost: 127.0.0.1:" + std::to_string(gateway) +
                                    "\r\nContent-Type: application/json\r\nContent-Length: " + std::to_string(body.size()) + "\r\n" +
                                    Headers("edit_page") + "\r\n" + body;
        const SOCKET ai = Connect(gateway);
        send(ai, request.data(), static_cast<int>(request.size()), 0);
        Sleep(400);
        closesocket(ai);
        Sleep(1500);
        CHECK(ides[1]->Do("w") == 0);
        CHECK(Use(gateway, "edit_page", {{"project", "乙"}}).pid() == ides[1]->id() && ides[1]->Do("w") == 1);
    }
    for (const bool write : {false, true}) {
        Later call(gateway, write ? "edit_page" : "read_page", {{"project", "乙"}, {"ms", 3000}});
        Sleep(400);
        ides[1]->Kill();
        CHECK(call.Get().Refused("在处理时关闭了") && call.Get().Refused(write ? "不要直接重试" : "核对后重试"));
        CHECK(call.seconds() < 2);
        ides.pop_back();
        for (auto& ide : StartIdes({b})) ides.push_back(std::move(ide));
        ides[1]->Do("b");
    }
    {
        ides[1]->Suspend();
        Later write(gateway, "edit_page", {{"project", "乙"}});
        Sleep(200);
        CHECK(Use(gateway, "read_page", {{"project", "甲"}}).pid() == ides[0]->id());  // 不影响别的
        CHECK(Use(gateway, "get_current_eide_info").Listed() == 2);
        CHECK(write.Get().Refused("没有响应") && write.Get().Refused("不要直接重试"));
        std::printf("     gave up on a suspended target in %.1f s\n", write.seconds());
        CHECK(write.seconds() < 15);
        ides[1]->Resume();
        Sleep(500);
        CHECK(ides[1]->Do("w") == 0);
    }
}

// 易语言用 ANSI 接口打开文件：路径里有系统代码页表示不了的字符时，不能编译到那里。
bool SystemCanSpell(const std::wstring& text) {
    if (GetACP() == CP_UTF8) return true;
    BOOL replaced = FALSE;
    WideCharToMultiByte(CP_ACP, WC_NO_BEST_FIT_CHARS, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, &replaced);
    return !replaced;
}

// 编译：按编号转发，状态，同一个输出文件。输出目录用英文名，这些和系统代码页无关。
void TestCompile(const std::filesystem::path& folder) {
    const Projects projects(folder, L"compile");
    const auto a = projects.Create(L"甲.e"), b = projects.Create(L"乙.e");
    const Children ides = StartIdes({a, b});
    const int gateway = Gateway();
    const std::string output = Text(a.parent_path() / L"Out.exe"), spelled = Text(projects.OtherSpelling() / L"out");
    const Answer started = Use(gateway, "compile", {{"project", "甲"}, {"output_path", output}});
    CHECK(started.content.value("running", false));
    const std::string id = started.content.value("compile_id", "");
    CHECK(id.starts_with(std::to_string(ides[0]->id()) + "-"));

    const Answer second = Use(gateway, "compile", {{"project", "乙"}, {"output_path", spelled}});
    CHECK(second.Refused("另一个易语言正在编译到同一个文件"));
    const Answer all = Use(gateway, "get_current_eide_info");
    for (const json& item : all.content["ides"]) {
        CHECK(item["state"] == (item["pid"] == ides[0]->id() ? "compiling" : "idle"));
    }
    Answer done;
    for (int i = 0; i < 20 && (i == 0 || done.content.value("running", false)); ++i) {
        done = Use(gateway, "compile", {{"compile_id", id}});
    }
    CHECK(!done.failed && done.content["ok"] == true && done.content["output_path"] == output);
    for (int i = 0; i < 6; ++i) CHECK(Use(gateway, "compile", {{"compile_id", id}}).content.value("ok", false));
    CHECK(Use(gateway, "compile", {{"compile_id", "99999999-1"}}).Refused("没有这个 compile_id"));
    CHECK(Use(ides[1]->port(), "compile", {{"compile_id", id}}).Refused("没有这个 compile_id"));
    CHECK(Use(gateway, "get_current_eide_info").content["ides"][0]["state"] == "idle");
    CHECK(Use(gateway, "compile", {{"project", "乙"}, {"output_path", spelled}}).content.value("running", false));

    // 中文目录：中文系统上能编译，系统代码页表示不了时要拒绝并说清原因。
    const std::filesystem::path chinese = folder / L"中文输出";
    std::filesystem::create_directories(chinese);
    const Answer there = Use(gateway, "compile", {{"project", "甲"}, {"output_path", Text(chinese / L"Out.exe")}});
    CHECK(SystemCanSpell(chinese.wstring()) ? there.content.value("running", false) : there.Refused("系统代码页"));
}

}  // namespace

int main(int argc, char** argv) {
    const WinsockScope winsock;
    if (argc > 2 && std::string(argv[1]) == "--slow-announce") SlowDownAnnounce(std::stoul(argv[2]));
    if (argc > 1) return RunIde();
    SetConsoleOutputCP(CP_UTF8);
    const TestData data;
    KillChildrenOnExit();
    const Projects projects(data.path);
    TestSingle(projects);
    TestChoose(projects);
    TestDuplicates(projects);
    TestNoList(projects);
    TestAtSign(projects);
    TestMovedPort(projects);
    TestNoGateway(projects);
    TestParallel(projects);
    TestCompile(data.path);
    TestFlood(projects);
    TestInterrupted(projects);
    return Failures();
}
