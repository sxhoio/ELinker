#include "debug_tool.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <optional>
#include <string>
#include <utility>

#include "app_data.h"
#include "arguments.h"
#include "compile/error.h"
#include "compile_job.h"
#include "compile_tool.h"
#include "ide.h"
#include "ide/debug_run.h"
#include "ide/gbk.h"
#include "text.h"
#include "tool_support.h"

using nlohmann::json;
using std::chrono::milliseconds;
using std::chrono::seconds;
using debug_run::State;

namespace {

void AddNote(json& result, const std::string& note) {
    const std::string old = result.value("note", std::string());
    result["note"] = old + Sentence(note);
}

const char* StateName(State state) {
    switch (state) {
        case State::kNotRunning: return "not_running";
        case State::kPaused: return "paused";
        default: return "running";
    }
}

// ---------------------------------------------------------------- 程序开着的消息框

// 程序可能没有响应，所以带超时，全部加起来也不超过 deadline。取不到时用系统里记着的那份，它不用等对方。
std::wstring TextOf(HWND window, ULONGLONG deadline) {
    wchar_t text[2000] = L"";
    const ULONGLONG now = GetTickCount64();
    DWORD_PTR length = 0;
    if (now >= deadline || !SendMessageTimeoutW(window, WM_GETTEXT, std::size(text), reinterpret_cast<LPARAM>(text), SMTO_ABORTIFHUNG,
                                                static_cast<UINT>(deadline - now), &length)) {
        text[0] = 0;
        GetWindowTextW(window, text, static_cast<int>(std::size(text)));
    }
    text[std::size(text) - 1] = 0;
    return text;
}

json OpenDialogs(DWORD process_id) {
    constexpr ULONGLONG kLimit = 300;
    constexpr std::size_t kMost = 10;
    const ULONGLONG deadline = GetTickCount64() + kLimit;
    json dialogs = json::array();
    // 对话框的窗口类是 #32770，消息框也是。
    for (HWND window = nullptr; dialogs.size() < kMost && (window = FindWindowExW(nullptr, window, L"#32770", nullptr)) != nullptr;) {
        DWORD owner = 0;
        GetWindowThreadProcessId(window, &owner);
        if (owner != process_id || !IsWindowVisible(window)) {
            continue;
        }
        std::wstring text;
        for (HWND child = GetWindow(window, GW_CHILD); child; child = GetWindow(child, GW_HWNDNEXT)) {
            wchar_t name[16] = L"";
            GetClassNameW(child, name, static_cast<int>(std::size(name)));
            if (CompareStringOrdinal(name, -1, L"Button", -1, TRUE) == CSTR_EQUAL) {
                continue;
            }
            if (const std::wstring part = TextOf(child, deadline); !part.empty()) {
                text += (text.empty() ? L"" : L"\n") + part;
            }
        }
        dialogs.push_back(JsonObject({{"title", ToUtf8(TextOf(window, deadline))}, {"text", ToUtf8(text)}}));
    }
    return dialogs;
}

// ---------------------------------------------------------------- 退出码

void AddExitCode(json& result, const debug_run::Run& run) {
    // 通知“运行结束”时进程可能还差一点没退完。
    DWORD code = 0;
    if (!run.process || WaitForSingleObject(run.process.get(), 1000) != WAIT_OBJECT_0 ||
        !GetExitCodeProcess(run.process.get(), &code)) {
        return;
    }
    result["exit_code"] = code;
    if (run.stopped) {
        AddNote(result, "程序是用 debug 停下来的，不是自己退出的");
        return;
    }
    if (code < 0xC0000000 || code >= 0xD0000000) {  // 系统结束出错的程序时用这一段
        return;
    }
    const char* reason = "";
    switch (code) {
        case 0xC0000005: reason = "访问了非法内存"; break;
        case 0xC0000094: reason = "整数除以零"; break;
        case 0xC00000FD: reason = "栈溢出，多半是没有尽头的递归"; break;
        case 0xC0000135: reason = "缺少 DLL"; break;
        default: break;
    }
    char text[200];
    std::snprintf(text, sizeof(text), "程序异常退出：0x%08lX%s%s", code, *reason ? "，" : "", reason);
    AddNote(result, text);
}

// ---------------------------------------------------------------- 工具

json Pending(const std::string& elapsed) {
    json result = JsonObject({{"state", "not_running"},
                              {"output", ""},
                              {"next_cursor", debug_run::EndCursor()},
                              {"has_more", false}});
    AddNote(result, "还在编译，" + elapsed + "，编译成功就会自动运行。之后用 read 看有没有启动和程序的输出，可以给 wait_seconds。"
                    "编译完成前这个工程不能读写");
    return result;
}

class DebugTool {
public:
    DebugTool(MainThread& main_thread, std::shared_ptr<Workspace> workspace)
        : main_thread_(main_thread),
          ide_window_(ide::MainWindow()),
          workspace_(std::move(workspace)),
          host_(MakeCompileHost(main_thread)) {
        main_thread.OnStop([waiter = waiter_] { debug_run::Cancel(*waiter); });
    }

    json Call(const json& arguments) {
        const std::string action = arguments.at("action").get<std::string>();
        const seconds wait(arguments.value("wait_seconds", 0));
        std::optional<std::string> cursor;
        if (const auto given = arguments.find("cursor"); given != arguments.end()) {
            cursor = given->get<std::string>();
        }
        if (action == "read") {
            return Read(cursor, wait);
        }
        // 每次都读磁盘：几个 IDE 共用一份设置，用户可能是在别的 IDE 里改的。出过严重错误时先说那件事。
        if (!project::CrashedIn() && !LoadConfig().allow_run) {
            throw ToolError(std::string("用户没有允许 AI 运行工程，没有") + (action == "start" ? "启动" : "停止") +
                            "。需要时，请让用户在 ELinker 设置页的“状态”里勾选“允许 AI 运行工程”，或者自己在易语言里操作。");
        }
        return action == "start" ? Start(wait) : Stop();
    }

private:
    json Start(seconds wait) {
        jobs_.RequireIdle();
        RequireNotCompiling();
        RequireSupportedIde();
        RequireNoDialog(ide_window_);
        json result = jobs_.Start(nullptr, [host = host_, workspace = workspace_] { return Launch(host, *workspace); });
        if (!result.value("started", false)) {
            return result;  // 编译失败，或者还没编译完
        }
        debug_run::WaitEnd(*waiter_, wait);
        result = Report(debug_run::StartCursor());
        result["started"] = true;
        return result;
    }

    // 在编译线程执行。启动了就只返回 started，输出由调用者去取。
    static json Launch(const compile::Host& host, Workspace& workspace) {
        compile::Started started;
        try {
            workspace.BeforeCompile();
            started = Explain([&] { return compile::StartDebug(host); });
        } catch (const compile::Error& error) {
            throw ToolError(Sentence(error.what()));
        }
        if (started.ok) {
            return JsonObject({{"started", true}});
        }
        json result = JsonObject({{"state", "not_running"},
                                  {"started", false},
                                  {"output", ""},
                                  {"next_cursor", debug_run::EndCursor()},
                                  {"has_more", false}});
        if (!started.diagnostics.empty()) {
            int warnings = 0;
            result["diagnostics"] = DiagnosticsJson(started.diagnostics, warnings);
        }
        AddNote(result, "没有启动。" + started.error);
        return result;
    }

    json Stop() {
        RequireNotCompiling();
        RequireSupportedIde();
        bool ended = debug_run::GetState() == State::kNotRunning;
        if (ended) {
            Watch();
        }
        // IDE 放行断点的办法有很小的机会不起作用，所以隔一会儿没停下来就再来一次。
        for (const milliseconds limit : {milliseconds(2000), milliseconds(3000)}) {
            if (ended) {
                break;
            }
            RequestScope::ConfirmNextCall();
            Explain([&] {
                return main_thread_.Call([] {
                    debug_run::Watch();  // 靠它知道什么时候结束
                    debug_run::Stop();
                    return true;
                });
            });
            ended = debug_run::WaitEnd(*waiter_, limit);
        }
        if (!ended) {
            throw ToolError("已经要求停止，但 5 秒内程序没有停下来。请稍后用 read 看状态，还在运行就让用户在易语言里停止。");
        }
        return Report(std::nullopt);
    }

    json Read(const std::optional<std::string>& cursor, seconds wait) {
        RequireSupportedIde();
        const auto begin = std::chrono::steady_clock::now();
        // 上一次 start 没等到结果就返回了。它失败以后用户又自己运行了的，不用再说那次失败。
        const auto running = [] { return debug_run::GetState() != State::kNotRunning; };
        std::optional<json> late;
        try {
            late = jobs_.CollectLatest(wait);
        } catch (...) {
            if (!running()) {
                throw;
            }
        }
        if (late && !late->value("started", false)) {
            if (!late->contains("started") || !running()) {  // 没有 started 的是还在编译
                return std::move(*late);
            }
            late.reset();
        }
        std::string problem;
        if (!debug_run::watching()) {
            problem = Watch();
        }
        const auto left = std::chrono::duration_cast<milliseconds>(wait - (std::chrono::steady_clock::now() - begin));
        if (left > milliseconds::zero()) {
            debug_run::WaitOutput(*waiter_, cursor.value_or(late ? debug_run::StartCursor() : debug_run::EndCursor()), left);
        }
        json result = Report(cursor || !late ? cursor : debug_run::StartCursor());
        if (late) {
            result["started"] = true;
        }
        if (!problem.empty()) {
            AddNote(result, "还没有开始记录输出：" + problem);
        }
        return result;
    }

    // 开始记录。主线程现在没空时不算失败，返回原因，下次再试。
    std::string Watch() {
        if (const std::string busy = compile::Busy(); !busy.empty()) {
            return busy;
        }
        try {
            main_thread_.Call([] { return debug_run::Watch(), true; });
        } catch (const MainThreadBusy&) {
            return "IDE 正在忙，请稍后再读一次";
        } catch (...) {
            ThrowAsToolError();
        }
        return {};
    }

    static json Report(const std::optional<std::string>& cursor) {
        // 先看状态再取输出：程序结束以前的输出这时一定都记下了，看到 not_running 就不会漏。
        const State state = debug_run::GetState();
        const debug_run::Run run = debug_run::LastRun();
        const auto part = debug_run::Read(cursor);
        if (!part) {
            throw ToolError("cursor 的格式不对。请照抄上次返回的 next_cursor；不给 cursor 就取最后一段。");
        }
        json result = JsonObject({{"state", StateName(state)},
                                  {"output", GbkToUtf8(part->text)},
                                  {"next_cursor", part->next_cursor},
                                  {"has_more", part->has_more}});
        if (part->lost) {
            result["lost"] = true;
        }
        if (run.missed) {
            AddNote(result, "第一次调用 debug 时程序已经在运行，这次运行的输出取不到，下次运行才有");
        } else if (part->other_run) {
            AddNote(result, "cursor 是以前某次运行的，改为从最近这次运行的开头读");
        } else if (part->skipped) {
            AddNote(result, "这是最后一段，要从头读就把 cursor 设为 " + debug_run::StartCursor());
        }
        if (state == State::kNotRunning) {
            AddExitCode(result, run);
        } else if (const DWORD id = debug_run::ProcessId()) {
            if (json dialogs = OpenDialogs(id); !dialogs.empty()) {
                result["dialogs"] = std::move(dialogs);
            }
        }
        return result;
    }

    MainThread& main_thread_;
    const HWND ide_window_;
    const std::shared_ptr<Workspace> workspace_;
    const compile::Host host_;
    const std::shared_ptr<debug_run::Waiter> waiter_ = std::make_shared<debug_run::Waiter>();
    CompileJobs jobs_{seconds(20), Pending};  // 最先销毁：要等编译线程结束，它用到上面几项
};

}  // namespace

Tool MakeDebugTool(MainThread& main_thread, const std::shared_ptr<Workspace>& workspace) {
    return {
        "debug", "调试运行",
        "调试运行 IDE 里当前的工程，读程序用“输出调试文本”输出的内容。start 会真的执行程序，和用户按 F5 一样，"
        "只在用户希望运行时调用；包括没保存的修改，不保存工程。想看什么，就先在代码里写“输出调试文本 (…)”，再 start，然后 read。"
        "state 是 not_running、running 或 paused（停在断点或“暂停 ()”，要继续只能由用户操作）。"
        "output 每条输出一行，一次最多 32 KB；has_more 为 true 就把 next_cursor 填进 cursor 接着读；lost 表示太多，最旧的丢了。"
        "编译出错时 started 为 false，原因在 diagnostics。程序结束后有 exit_code，异常退出时 note 有说明。"
        "越界、除以零这类错误只弹消息框，程序不会退出，内容在 dialogs，看完用 stop 停止。"
        "运行中不能改代码，要先 stop。只读得到“输出调试文本”，读不到控制台的“标准输出”。"
        "用户要先在 ELinker 设置页的“状态”里勾选“允许 AI 运行工程”（默认不勾），没勾时 start 和 stop 会拒绝。",
        [tool = std::make_shared<DebugTool>(main_thread, workspace)](int, const json& arguments) { return tool->Call(arguments); },
        ParseJson(R"({"additionalProperties":false,"type":"object","required":["action"],"properties":{
          "action":{"description":"start 编译并启动，stop 停止，read 读状态和输出","enum":["start","stop","read"],"type":"string"},
          "cursor":{"description":"只用于 read：照抄上次返回的 next_cursor，只取它后面的输出。不给就取最近一次运行的最后一段","type":"string"},
          "wait_seconds":{"description":"最多等几秒，默认 0。start 等到程序结束，read 等到有新输出或程序结束，到时间照常返回","type":"integer","minimum":0,"maximum":20}}})"),
        false,
    };
}
