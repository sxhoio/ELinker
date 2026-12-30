#include "ide/debug_run.h"

#include <detours.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <string_view>

#include "ide/access.h"
#include "ide/entries.h"
#include "ide/output_hook.h"
#include "ide/page_writer.h"
#include "ide/project.h"
#include "module.h"

namespace debug_run {
namespace {

using namespace project::access;
using project::Error;
using Reason = Error::Reason;
using Clock = std::chrono::steady_clock;

constexpr std::uintptr_t kState = 0x675AF0;           // 0 没有运行，1 正在运行，2 停在断点
constexpr std::uintptr_t kProcess = 0x675C1C;         // 被调试程序的 PROCESS_INFORMATION，结束后清 0
constexpr std::uintptr_t kProcessId = 0x675C24;

// 不放进 entries 的总表：那张表有一处不符，读写和编译就全部停用。
const void* Address(std::uintptr_t address) {
    return reinterpret_cast<const void*>(ide_version::Moved(address));
}
const entries::Entry kEntries[] = {
    {"启动调试运行", Address(0x40A190),
     "55 8B EC 6A FF 68 ?? ?? ?? ?? 64 A1 00 00 00 00 50 64 89 25 00 00 00 00 81 EC 08 05 00 00 56 89 8D 00 FB FF FF 8B "
     "8D 00 FB FF FF", 5},
    {"调试线程", Address(0x42F020),
     "55 8B EC 6A FF 68 ?? ?? ?? ?? 64 A1 00 00 00 00 50 64 89 25 00 00 00 00 81 EC 24 04 00 00 A1 ?? ?? ?? ?? 53 56 57 "
     "89 45 EC 8B 0D ?? ?? ?? ?? 33 DB", 5},
    {"运行结束", Address(0x42FDF0),
     "56 57 6A 01 68 ?? ?? ?? ?? B9 ?? ?? ?? ?? E8 ?? ?? ?? ?? B9 ?? ?? ?? ?? C7 05 F0 5A 67 00 00 00 00 00 E8 ?? ?? ?? "
     "?? B9 ?? ?? ?? ??", 9},
    {"停止调试运行", Address(0x42FF60),
     "8B 81 10 04 00 00 85 C0 74 26 C7 81 0C 07 00 00 00 00 00 00 8B 81 58 05 00 00 50 FF 15 ?? ?? ?? ?? 8B 0D 1C 5C 67 "
     "00 6A 00 51 FF 15 ?? ?? ?? ??", 6, 0, true},
    {"停在断点", Address(0x477C70),
     "55 8B EC 6A FF 68 ?? ?? ?? ?? 64 A1 00 00 00 00 50 64 89 25 00 00 00 00 81 EC 48 03 00 00 53 56 8B 75 08 57 81 FE "
     "04 00 00 80", 5},
    // 下面两处不调用，只确认 IDE 往输出窗口写的程序输出一定带着“* ”（见 OnOutput）、结束时通知主窗口。
    {"调试输出", Address(0x42F4EA), "80 3E 2A 75 13 80 7E 01 20 75 0D 6A 01 56 B9 ?? ?? ?? ?? E8 ?? ?? ?? ?? 56 E8 ?? ?? ?? ??"},
    {"通知运行结束", Address(0x42FCB6), "A1 ?? ?? ?? ?? 53 53 68 B9 8B 00 00 8B 48 1C 51 FF 15 ?? ?? ?? ?? 8B 4D F4", 0, 0, true},
};

// 主窗口处理“运行结束”的消息：输出一句话，把状态清 0。没有参数，只在主线程执行。
auto real_finish = reinterpret_cast<void(__thiscall*)(void* self)>(ide_version::Moved(0x42FDF0));
auto real_create_process = CreateProcessA;  // 调试线程用它启动程序
auto real_wait_for_debug_event = WaitForDebugEvent;  // 调试线程用它等程序的调试事件

// 钩子会一直用到进程结束，所以不析构。
struct Monitor {
    std::mutex mutex;  // 保护以下全部
    std::condition_variable changed;
    DebugOutput output{GetCurrentProcessId()};
    bool running = false;
    DWORD debug_thread = 0;  // IDE 的调试线程，程序的输出由它收
    Run run;
};
Monitor& Shared() {
    static Monitor& monitor = *new Monitor;
    return monitor;
}

// 以下两项只在主线程改。
bool g_finish_hooked = false;
std::atomic<bool> g_watching = false;
DWORD g_main_thread = 0;

int StateValue() {
    return *reinterpret_cast<const volatile int*>(ide_version::Moved(kState));
}

// ---------------------------------------------------------------- 钩子

// 记下调试线程得到的一条。别的线程的不要。
void Record(std::string_view line) {
    Monitor& monitor = Shared();
    const std::lock_guard lock(monitor.mutex);
    if (monitor.debug_thread == GetCurrentThreadId()) {
        monitor.output.Append(line);
        monitor.changed.notify_all();
    }
}

// 程序的输出直接从调试事件里取，不能等 IDE 往输出窗口写：eide 的 eFix 也接管了这个函数，它把文字送到自己的输出窗口，
// 再把事件里的长度改成 0，IDE 就什么也不写了。我们和它谁先谁后都行，它不改文本的地址，见 ReadDebugText。
BOOL WINAPI OnWaitForDebugEvent(LPDEBUG_EVENT event, DWORD milliseconds) {
    const BOOL received = real_wait_for_debug_event(event, milliseconds);
    if (!received || event->dwDebugEventCode != OUTPUT_DEBUG_STRING_EVENT || event->dwProcessId != ProcessId() ||
        event->u.DebugString.fUnicode) {  // “输出调试文本”只用 ANSI 的
        return received;
    }
    const DWORD error = GetLastError();
    try {
        // IDE 的这个句柄由调试线程自己关，在这里一定有效。
        if (const auto text = ReadDebugText(At<HANDLE>(kProcess), event->u.DebugString.lpDebugStringData)) {
            Record(*text);
        }
    } catch (...) {
    }
    SetLastError(error);
    return received;
}

// 钩子里我们自己的异常不能漏给 IDE：它的调试线程没人接，整个 IDE 会退出。
void OnOutput(const char* text) try {
    if (!text) {
        return;
    }
    if (GetCurrentThreadId() == g_main_thread) {
        // 状态变成 1 以后，IDE 马上在主线程输出“开始运行被调试程序”，然后才启动调试线程。
        if (StateValue() == 1) {
            Monitor& monitor = Shared();
            const std::lock_guard lock(monitor.mutex);
            if (!monitor.running) {
                monitor.running = true;
                monitor.debug_thread = 0;
                monitor.run = {};
                monitor.output.Begin();
            }
        }
        return;
    }
    // 带“* ”的是程序的输出，OnWaitForDebugEvent 已经记过。剩下的是 IDE 自己的话：异常提示、启动失败的原因。
    if (const std::string_view line = text; !line.starts_with("* ")) {
        Record(line);
    }
} catch (...) {
}

// IDE 在通知“运行结束”以前就关掉了进程句柄，要取退出码只能在启动时自己留一份。
BOOL WINAPI OnCreateProcess(LPCSTR program, LPSTR command, LPSECURITY_ATTRIBUTES process, LPSECURITY_ATTRIBUTES thread,
                            BOOL inherit, DWORD flags, LPVOID environment, LPCSTR directory, LPSTARTUPINFOA startup,
                            LPPROCESS_INFORMATION information) {
    const BOOL created =
        real_create_process(program, command, process, thread, inherit, flags, environment, directory, startup, information);
    if (information != reinterpret_cast<LPPROCESS_INFORMATION>(ide_version::Moved(kProcess))) {
        return created;
    }
    const DWORD error = GetLastError();
    HANDLE copy = nullptr;
    if (created) {
        DuplicateHandle(GetCurrentProcess(), information->hProcess, GetCurrentProcess(), &copy,
                        PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_TERMINATE | SYNCHRONIZE, FALSE, 0);
    }
    try {
        Monitor& monitor = Shared();
        const std::lock_guard lock(monitor.mutex);
        monitor.debug_thread = GetCurrentThreadId();
        if (created && monitor.run.stopped) {
            TerminateProcess(information->hProcess, 0);  // 创建时杀毒软件可能要查一两秒，这期间就要求停止了
        }
        if (copy) {
            monitor.run.process = std::shared_ptr<void>(copy, CloseHandle);  // 内存不够时它会关掉 copy，只是取不到退出码
        }
    } catch (...) {
    }
    SetLastError(error);
    return created;
}

// 只在没有运行、也没有在编译时挂：调试线程可能正在执行要改写的那几个字节。
bool HookOutput() {
    if (g_watching || StateValue() != 0 || output_hook::g_listener) {
        return g_watching;
    }
    if (!output_hook::Verify()) {
        return false;
    }
    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());
    output_hook::Attach();
    DetourAttach(reinterpret_cast<void**>(&real_create_process), reinterpret_cast<void*>(OnCreateProcess));
    DetourAttach(reinterpret_cast<void**>(&real_wait_for_debug_event), reinterpret_cast<void*>(OnWaitForDebugEvent));
    if (DetourTransactionCommit() != NO_ERROR) {
        return false;
    }
    output_hook::Keep();
    output_hook::g_watcher = OnOutput;
    g_watching = true;
    return true;
}

void __fastcall OnFinish(void* self, void*) {
    real_finish(self);
    Monitor& monitor = Shared();
    {
        const std::lock_guard lock(monitor.mutex);
        monitor.running = false;
        monitor.changed.notify_all();
    }
    HookOutput();  // 第一次调用时程序正在运行的，现在补上
}

void CheckEntries() {
    static bool checked = false;  // 我们自己挂过以后也认得，但没有必要再看
    if (checked) {
        return;
    }
    for (const entries::Entry& entry : kEntries) {
        bool same = false;
        guard::Run([&] { same = entries::Compare(entries::ForThisIde(entry)) == std::string_view::npos; });
        if (!same) {
            char message[200];
            std::snprintf(message, sizeof(message),
                          "这个 e.exe 的“%s”（0x%zX）和预期不同，不能用 debug。读写代码和编译不受影响", entry.name,
                          reinterpret_cast<std::size_t>(entry.address));
            throw Error(Reason::kUnsupported, message);
        }
    }
    checked = true;
}

// 程序是不是已经结束。这时 IDE 可能已经关掉它的进程句柄，只是还没清 0。
bool Ended(HANDLE process, int state) {
    if (WaitForSingleObject(process, 0) == WAIT_OBJECT_0) {
        return true;
    }
    // IDE 一收到退出事件就关句柄，那时进程还没有信号，但是已经有退出码（实测）。
    // 停在断点时不能这样看：结束以后、放行以前也有退出码，那时还需要 IDE 放行，句柄也还没关。
    DWORD code = STILL_ACTIVE;
    return state != 2 && GetExitCodeProcess(process, &code) && code != STILL_ACTIVE;
}

}  // namespace

State GetState() {
    switch (StateValue()) {
        case 0: return State::kNotRunning;
        case 2: return State::kPaused;
        default: return State::kRunning;
    }
}

bool watching() {
    return g_watching;
}

void Watch() {
    if (g_watching) {
        return;
    }
    CheckEntries();
    Shared();  // 先建好，钩子里就不用再分配
    g_main_thread = GetCurrentThreadId();
    constexpr char kFailed[] = "不能接管 IDE 的调试输出，debug 用不了。读写代码和编译不受影响";
    if (!g_finish_hooked) {
        DetourTransactionBegin();
        DetourUpdateThread(GetCurrentThread());
        DetourAttach(reinterpret_cast<void**>(&real_finish), reinterpret_cast<void*>(OnFinish));
        if (DetourTransactionCommit() != NO_ERROR) {
            throw Error(Reason::kFailed, kFailed);
        }
        g_finish_hooked = true;
        KeepLoaded();
    }
    if (StateValue() != 0) {
        Monitor& monitor = Shared();
        const std::lock_guard lock(monitor.mutex);
        if (!monitor.running) {
            monitor.running = true;
            monitor.run = {.missed = true};
        }
    } else if (!HookOutput()) {
        throw Error(Reason::kFailed, kFailed);
    }
}

void CheckStartable() {
    const project::State state = project::GetState();
    if (state.debugging) {
        // 状态是 2 时再执行启动命令等于“继续”。
        throw Error(Reason::kBusy, GetState() == State::kPaused
                                       ? "程序正停在断点或者“暂停 ()”，没有重新启动。要继续由用户在 IDE 里操作；要重新运行，先用 debug 停止"
                                       : "程序已经在运行，没有重新启动。用 read 看输出，要重新运行就先用 debug 停止");
    }
    if (project::UndoPoint().typing()) {
        throw Error(Reason::kBusy, "用户正在编辑代码，没有启动。他停下 5 秒后就能启动，请过几秒再试");
    }
    project::DropStaleDesigner();
}

void Stop() {
    constexpr int kEndRun = 0x05020003;  // FN_END_RUN，菜单“停止”用的也是它
    CheckAccess();
    const int state = StateValue();
    if (state == 0) {
        return;
    }
    {
        // 程序还没创建出来时，IDE 的停止不起作用，由 OnCreateProcess 看到这个标志再结束它。
        Monitor& monitor = Shared();
        const std::lock_guard lock(monitor.mutex);
        if (monitor.run.process && Ended(monitor.run.process.get(), state)) {
            return;  // 等 IDE 收尾就行。IDE 的停止会用那个可能已经关掉的句柄，编号也许已经是别的东西的
        }
        monitor.run.stopped = true;
    }
    Protect("停止调试运行", [&] {
        if (state == 2) {
            // IDE 自己是先放行、再结束，断点后面的代码会跑一小段。先结束的话，放行以后程序的线程不会再执行。
            TerminateProcess(At<HANDLE>(kProcess), 0);
        }
        entries::RunHostCommand(kHost, kEndRun, 0xF, nullptr, nullptr);
    });
}

void Cancel(Waiter& waiter) {
    Monitor& monitor = Shared();
    const std::lock_guard lock(monitor.mutex);
    waiter.cancelled = true;
    monitor.changed.notify_all();
}

bool WaitEnd(const Waiter& waiter, std::chrono::milliseconds limit) {
    Monitor& monitor = Shared();
    std::unique_lock lock(monitor.mutex);
    monitor.changed.wait_for(lock, limit, [&] { return waiter.cancelled || !monitor.running; });
    return !monitor.running;
}

void WaitOutput(const Waiter& waiter, const std::string& cursor, std::chrono::milliseconds limit) {
    constexpr std::chrono::milliseconds kGather{100};
    Monitor& monitor = Shared();
    std::unique_lock lock(monitor.mutex);
    const auto over = [&] { return waiter.cancelled || !monitor.running; };
    const auto ready = [&] { return over() || monitor.output.HasAfter(cursor); };
    if (ready()) {
        return;
    }
    const auto deadline = Clock::now() + limit;
    if (monitor.changed.wait_until(lock, deadline, ready)) {
        // 程序往往接着还要输出，或者马上停在断点、退出，稍等一下一起返回。
        monitor.changed.wait_until(lock, std::min(deadline, Clock::now() + kGather), over);
    }
}

std::optional<DebugOutput::Part> Read(const std::optional<std::string>& cursor) {
    Monitor& monitor = Shared();
    const std::lock_guard lock(monitor.mutex);
    return monitor.output.Read(cursor);
}

std::string StartCursor() {
    Monitor& monitor = Shared();
    const std::lock_guard lock(monitor.mutex);
    return monitor.output.StartCursor();
}

std::string EndCursor() {
    Monitor& monitor = Shared();
    const std::lock_guard lock(monitor.mutex);
    return monitor.output.EndCursor();
}

Run LastRun() {
    Monitor& monitor = Shared();
    const std::lock_guard lock(monitor.mutex);
    return monitor.run;
}

DWORD ProcessId() {
    return *reinterpret_cast<const volatile DWORD*>(ide_version::Moved(kProcessId));
}

}  // namespace debug_run
