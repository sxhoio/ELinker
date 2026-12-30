#include "compile/ide_run.h"

#include <epl_sdk.h>

#include <PublicIDEFunctions.h>
#include <detours.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <filesystem>
#include <optional>
#include <utility>

#include "app_data.h"
#include "compile/error.h"
#include "compile/link_actions.h"
#include "compile/linker.h"
#include "compile/prompts.h"
#include "ide/access.h"
#include "ide/entries.h"
#include "ide/guard.h"
#include "ide/debug_run.h"
#include "ide/output_hook.h"
#include "ide/page_writer.h"
#include "ide/project.h"
#include "ide/recovery.h"
#include "ide/rename.h"
#include "ide_info.h"
#include "text.h"

namespace compile {
namespace {

// ---------------------------------------------------------------- IDE 的数据和入口，依据

template <class T>
T& At(std::uintptr_t address) {
    return *reinterpret_cast<T*>(ide_version::Moved(address));
}

template <class T>
T& Field(void* object, std::size_t offset) {
    return *reinterpret_cast<T*>(static_cast<std::byte*>(object) + offset);
}

constexpr std::uintptr_t kProjectType = 0x6757B8;  // 0 窗口程序，1 控制台，2 动态库，1000 易模块
constexpr std::uintptr_t kOutputName = 0x675AE4;   // CString：预设的输出文件名，非空时 IDE 不弹保存框
constexpr std::uintptr_t kNoFileListDialog = 0x6756AC;  // 1 = 编译后不弹“写出支持库文件”对话框，只输出清单
constexpr std::uintptr_t kStaticCompiling = 0x676190;
constexpr std::uintptr_t kMuteOutput = 0x6760E4;    // 1 = 不往输出窗口写。IDE 统计要用的支持库时临时设上
constexpr std::uintptr_t kMainFrame = 0x67602C;    // 主框架对象指针
constexpr std::uintptr_t kEditors = 0x675B34;      // 已打开的编辑器：指针数组，后面是个数
constexpr std::uintptr_t kEditorCount = 0x675B38;
constexpr std::size_t kWindow = 0x1C;              // 窗口对象里的 HWND
constexpr std::size_t kOutputBar = 0x8B4;          // 主框架里的输出工具条
constexpr std::size_t kCaretRow = 0x74;            // 编辑器的光标行

// MFC 的 CString，只有一个指针。
struct CString {
    char* data;
};
const auto CopyString = reinterpret_cast<void(__thiscall*)(CString* self, const CString* source)>(ide_version::Moved(0x5BC196));
const auto AssignString = reinterpret_cast<void(__thiscall*)(CString* self, const CString* source)>(ide_version::Moved(0x5BC55A));
const auto SetString = reinterpret_cast<void(__thiscall*)(CString* self, const char* text)>(ide_version::Moved(0x5BC5AA));
const auto DestroyString = reinterpret_cast<void(__thiscall*)(CString* self)>(ide_version::Moved(0x5BC421));

// 把编辑器的光标移到第 sub 个子程序的 row 行。IDE 报错时用它定位，此时页面已经打开并激活。
auto real_go_to = reinterpret_cast<int(__thiscall*)(void* editor, int sub, int row, int column, int by_command)>(ide_version::Moved(0x4D0FE0));
// 编译以前逐条检查还是原文的语句。
auto real_check_text = entries::CheckText;
auto real_message_box_a = MessageBoxA;
auto real_message_box_w = MessageBoxW;
auto real_create_process = CreateProcessA;  // tools\link.dll 用它启动链接器和链接后动作

struct Entry {
    std::uintptr_t address;
    const char* code;  // 十六进制，?? 不比较
};
constexpr Entry kEntries[] = {
    {0x5BC196, "56 8B F1 8B 4C 24 08 8B 01 83 78 F4 00 7C 0E 89 06"},
    {0x5BC55A, "56 57 8B 7C 24 0C 8B F1 8B 0E 8B 07 3B C8 74 39"},
    {0x5BC5AA, "56 57 8B 7C 24 0C 8B F1 85 FF 75 04 33 C0 EB 07 57 FF 15 ?? ?? ?? ?? 57 50 8B CE E8 63 FF FF FF"},
    {0x5BC421, "56 8B F1 8B 06 8D 48 F4 3B 0D ?? ?? ?? ?? 74 18"},
    {0x4D0290, "64 A1 00 00 00 00 6A FF 68 ?? ?? ?? ?? 50 64 89 25 00 00 00 00 53 56 57 8B 7C 24 30"},
    {0x4D0FE0, "51 8B 44 24 08 56 8B F1 33 C9 85 C0 89 4C 24 04 7D 04 33 C0 EB 16 8D 4C 24 04"},
    // 下面两处不调用，只确认 IDE 确实按上面说的方式使用这两个变量。
    {0x43105D, "00 00 8B 55 0C 8B 02 8B 48 F8 85 C9 75 0E 8D 8E 04 04 00 00 51 8B CA E8"},
    {0x475123, "39 3D AC 56 67 00 0F 85 CB 04 00 00"},
};

// 核对上面的入口。开头是跳转说明有别的插件挂了钩子，它和我们的钩子可以共存，不算不符。
void CheckEntries() {
    const auto require = [](bool same, std::uintptr_t address) {
        if (!same) {
            char message[100];
            std::snprintf(message, sizeof(message), "主程序的入口 0x%zX 和预期不同，不能编译", address);
            throw Error(message);
        }
    };
    for (const Entry& entry : kEntries) {
        constexpr int kJumpSize = 5;
        const std::uintptr_t address = ide_version::Moved(entry.address);
        require(entries::Compare(entries::ForThisIde({"", reinterpret_cast<const void*>(address), entry.code, kJumpSize})) ==
                    std::string_view::npos,
                address);
    }
    require(output_hook::Verify(), ide_version::Moved(0x473EC0));  // 它可能被我们自己一直挂着，要另外核对
}

// ---------------------------------------------------------------- 类型和功能号

struct TargetInfo {
    Target target;
    int project_type;
    DWORD function;
    DWORD static_function;  // 0 = 不支持
    const char* name;
};
constexpr TargetInfo kTargets[] = {
    {Target::kWinExe, 0, FN_COMPILE_WINDOWS_EXE, FN_STATIC_COMPILE_WINDOWS_EXE, "Windows 窗口程序"},
    {Target::kWinConsoleExe, 1, FN_COMPILE_WINDOWS_CONOLE_EXE, FN_STATIC_COMPILE_WINDOWS_CONOLE_EXE,
     "Windows 控制台程序"},
    {Target::kWinDll, 2, FN_COMPILE_WINDOWS_DLL, FN_STATIC_COMPILE_WINDOWS_DLL, "Windows 动态链接库"},
    {Target::kEcom, 1000, FN_COMPILE_WINDOWS_ECOM, 0, "Windows 易模块"},
};

HWND MainWindow() {
    return Field<HWND>(At<void*>(kMainFrame), kWindow);
}

// 读不到就当作空文件，那样 IDE 也读不到。
std::string LinkIni() {
    const auto path = std::filesystem::path(IdePath()).parent_path() / L"tools" / L"link.ini";
    return ReadFileBytes(path.wstring(), 1024 * 1024);
}

// ---------------------------------------------------------------- 编译期间的接管

class Takeover* g_takeover = nullptr;  // 正在进行的接管；为空时钩子什么都不做。只在主线程使用
std::atomic<DWORD> g_takeover_thread = 0;  // 主线程，第一次接管时设好，以后不变

// 从构造到析构，IDE 主线程上的输出、提示框和报错定位都由我们接管。path 是编译的输出文件，空的表示调试运行。
class Takeover {
public:
    explicit Takeover(const std::string& path);
    ~Takeover();
    Takeover(const Takeover&) = delete;
    Takeover& operator=(const Takeover&) = delete;

    IdeOutcome outcome;
    void* jumped = nullptr;  // IDE 报错时跳到的编辑器

private:
    static Takeover* Current() {
        // 先看线程：主线程清空 g_takeover 时，别的线程可能正在钩子里。
        return GetCurrentThreadId() == g_takeover_thread ? g_takeover : nullptr;
    }
    static void OnAppend(const char* text, const char* newline);
    static int __fastcall OnGoTo(void* editor, void*, int sub, int row, int column, int by_command);
    static int __cdecl OnCheckText(std::uint32_t sub_id, void* sub, int offset, const char* text, int quiet, entries::Buffer* parsed,
                                   void* error, void* formatted, int a, int b, int c, int d, int e);
    static int WINAPI OnMessageBoxA(HWND owner, LPCSTR text, LPCSTR caption, UINT type);
    static int WINAPI OnMessageBoxW(HWND owner, LPCWSTR text, LPCWSTR caption, UINT type);
    static BOOL WINAPI OnCreateProcess(LPCSTR program, LPSTR command, LPSECURITY_ATTRIBUTES process, LPSECURITY_ATTRIBUTES thread,
                                       BOOL inherit, DWORD flags, LPVOID environment, LPCSTR directory, LPSTARTUPINFOA startup,
                                       LPPROCESS_INFORMATION information);
    static LRESULT CALLBACK OnDialog(int code, WPARAM wparam, LPARAM lparam);
    LONG Hook(bool install);

    int Reply(const std::string& text, UINT type);
    void Dismiss(HWND dialog);

    const DWORD thread_ = GetCurrentThreadId();
    const std::string path_;
    const ULONGLONG begin_ = GetTickCount64();
    FILETIME begin_time_;         // 和 begin_ 是同一时刻，用来和进程的启动时间比
    ULONGLONG dialog_since_ = 0;  // 从什么时候起，正在等的程序开着对话框；0 是没有
    const int project_type_ = At<int>(kProjectType);
    const int no_file_list_dialog_ = At<int>(kNoFileListDialog);
    // 还没检查过的语句编译时才检查，同名的东西有几个就会弹框让人选。
    const project::access::ExactNames exact_names_;
    std::optional<project::InheritedMethods> inherited_;  // 遇到第一条这样的语句时才有
    CString output_name_{};
    HHOOK dialog_hook_ = nullptr;
    std::vector<HWND> dialogs_;  // 编译期间新建、还没处理的对话框
    HeldLibraries libraries_;
};

LONG Takeover::Hook(bool install) {
    const struct {
        void** real;
        void* ours;
    } hooks[] = {
        {reinterpret_cast<void**>(&real_go_to), reinterpret_cast<void*>(OnGoTo)},
        {reinterpret_cast<void**>(&real_check_text), reinterpret_cast<void*>(OnCheckText)},
        {reinterpret_cast<void**>(&real_message_box_a), reinterpret_cast<void*>(OnMessageBoxA)},
        {reinterpret_cast<void**>(&real_message_box_w), reinterpret_cast<void*>(OnMessageBoxW)},
        {reinterpret_cast<void**>(&real_create_process), reinterpret_cast<void*>(OnCreateProcess)},
    };
    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());
    install ? output_hook::Attach() : output_hook::Detach();
    for (const auto& hook : hooks) {
        // 调试运行没有链接器要管。而且取消挂钩时，IDE 的调试线程可能正要用这个函数启动程序，不能去改它。
        if (path_.empty() && hook.ours == reinterpret_cast<void*>(OnCreateProcess)) {
            continue;
        }
        if (install) {
            DetourAttach(hook.real, hook.ours);
        } else {
            DetourDetach(hook.real, hook.ours);
        }
    }
    return DetourTransactionCommit();  // 前面任何一步失败，这里都会全部取消并返回错误
}

Takeover::Takeover(const std::string& path) : path_(path) {
    GetSystemTimeAsFileTime(&begin_time_);
    if (Hook(true) != NO_ERROR) {
        throw Error("不能接管 IDE 的输出，没有开始编译");
    }
    g_takeover = this;
    g_takeover_thread = thread_;
    output_hook::g_listener = OnAppend;
    dialog_hook_ = SetWindowsHookExW(WH_CBT, OnDialog, nullptr, thread_);

    // 这是 IDE 自己的机制：多文件工程（.epr）可以预设输出文件名，有它时不弹保存框，也不记录成上次编译的位置。
    // 调试运行的临时程序由 IDE 自己起名。
    if (!path_.empty()) {
        auto* const output_name = &At<CString>(kOutputName);
        CopyString(&output_name_, output_name);
        SetString(output_name, path.c_str());
    }
    At<int>(kNoFileListDialog) = 1;
}

Takeover::~Takeover() {
    if (!path_.empty()) {
        AssignString(&At<CString>(kOutputName), &output_name_);
        DestroyString(&output_name_);
    }
    At<int>(kNoFileListDialog) = no_file_list_dialog_;
    // 编译成别的类型时，IDE 自己临时改工程类型。以下几项它编译完都会恢复，只有中途抛出异常时才需要我们来做。
    At<int>(kProjectType) = project_type_;
    At<int>(kStaticCompiling) = 0;
    At<int>(kMuteOutput) = 0;

    UnhookWindowsHookEx(dialog_hook_);
    output_hook::g_listener = nullptr;
    g_takeover = nullptr;
    Hook(false);
}

void Takeover::OnAppend(const char* text, const char* newline) {
    if (Takeover* const takeover = Current()) {
        std::string& output = takeover->outcome.output;
        if (!text) {
            output.clear();
            return;
        }
        output += text;
        if (newline && !output.ends_with('\n')) {
            output += "\r\n";
        }
    }
}

int __fastcall Takeover::OnGoTo(void* editor, void*, int sub, int row, int column, int by_command) {
    if (Takeover* const takeover = Current()) {
        takeover->jumped = editor;
    }
    return real_go_to(editor, sub, row, column, by_command);
}

int __cdecl Takeover::OnCheckText(std::uint32_t sub_id, void* sub, int offset, const char* text, int quiet, entries::Buffer* parsed,
                                  void* error, void* formatted, int a, int b, int c, int d, int e) {
    int passed = 0;
    const auto check = [&] { passed = real_check_text(sub_id, sub, offset, text, quiet, parsed, error, formatted, a, b, c, d, e); };
    Takeover* const takeover = Current();
    if (!takeover) {
        check();
        return passed;
    }
    if (!takeover->inherited_) {
        takeover->inherited_.emplace();
    }
    takeover->inherited_->During(check);
    return passed;
}

int Takeover::Reply(const std::string& text, UINT type) {
    const ULONGLONG now = GetTickCount64();
    const std::wstring dialog = ChildDialog(begin_time_);
    if (dialog.empty()) {
        dialog_since_ = 0;
    } else if (dialog_since_ == 0) {
        dialog_since_ = now;
    }
    const Answer answer = Decide(text, type, now - begin_, dialog_since_ ? now - dialog_since_ : 0);
    outcome.prompts.push_back({text, answer.label});
    if (!dialog.empty() && answer.button == IDYES) {  // 被终止的原因在那个对话框里，要让调用者知道
        outcome.prompts.back().text += ToGbk(L"\n\n它开着对话框，一直没有人处理。程序和对话框的内容：\n" + dialog);
    }
    outcome.uncertain |= !answer.certain;
    return answer.button;
}

int WINAPI Takeover::OnMessageBoxA(HWND owner, LPCSTR text, LPCSTR caption, UINT type) {
    Takeover* const takeover = Current();
    return takeover ? takeover->Reply(text ? text : "", type) : real_message_box_a(owner, text, caption, type);
}

int WINAPI Takeover::OnMessageBoxW(HWND owner, LPCWSTR text, LPCWSTR caption, UINT type) {
    Takeover* const takeover = Current();
    return takeover ? takeover->Reply(text ? ToGbk(text) : "", type) : real_message_box_w(owner, text, caption, type);
}

// 几个易语言同时链接时，互相不能影响。链接器的临时文件放进输出文件所在的目录，那是这次编译专用的，结束后整个删除。
// 只改链接器的环境变量，不改 IDE 自己的：链接后动作可以写 $(OS_TEMP)，它启动的程序也可能一直开着，都不能用会被删掉的目录。
BOOL WINAPI Takeover::OnCreateProcess(LPCSTR program, LPSTR command, LPSECURITY_ATTRIBUTES process, LPSECURITY_ATTRIBUTES thread,
                                      BOOL inherit, DWORD flags, LPVOID environment, LPCSTR directory, LPSTARTUPINFOA startup,
                                      LPPROCESS_INFORMATION information) {
    std::wstring own;
    if (Takeover* const takeover = Current(); takeover && command && IsLinker(command, takeover->path_)) {
        takeover->libraries_.Hold(command);
        if (!environment && !(own = LinkerEnvironment(takeover->path_)).empty()) {
            environment = own.data();
            flags |= CREATE_UNICODE_ENVIRONMENT;
        }
    }
    return real_create_process(program, command, process, thread, inherit, flags, environment, directory, startup, information);
}

// 消息框以外的对话框，例如易模块的密码框、支持库自己的窗口。一律取消，并把编译当作失败。
LRESULT CALLBACK Takeover::OnDialog(int code, WPARAM wparam, LPARAM lparam) {
    if (Takeover* const takeover = Current()) {
        const HWND window = reinterpret_cast<HWND>(wparam);
        std::vector<HWND>& dialogs = takeover->dialogs_;
        if (code == HCBT_CREATEWND) {
            const CREATESTRUCTW& create = *reinterpret_cast<const CBT_CREATEWNDW*>(lparam)->lpcs;
            if (!(create.style & WS_CHILD) && GetClassLongW(window, GCW_ATOM) == 32770) {
                dialogs.push_back(window);
            }
        } else if (code == HCBT_ACTIVATE && std::erase(dialogs, window)) {
            takeover->Dismiss(window);  // 此时控件都已建好，窗口还没有显示
        }
    }
    return CallNextHookEx(nullptr, code, wparam, lparam);
}

void Takeover::Dismiss(HWND dialog) {
    outcome.prompts.push_back({ToGbk(DialogText(dialog)), "取消"});
    outcome.uncertain = true;
    PostMessageW(dialog, WM_COMMAND, IDCANCEL, 0);
}

// 接管 IDE，执行 function，结束后恢复原样。path 见 Takeover。
IdeOutcome Execute(DWORD function, const std::string& path, const Host& host) {
    IdeOutcome outcome;
    DWORD exception = 0;
    void* editor = nullptr;
    project::UndoPoint point;
    {
        Takeover takeover(path);
        exception = guard::Run([&] { entries::WithOriginalCheck([&] { host.run_function(function, nullptr, nullptr); }); });
        outcome = std::move(takeover.outcome);
        editor = takeover.jumped;
    }
    if (exception) {
        // IDE 编译以前先检查还是原文的语句，记作一次修改。在这中间出错，修改没有提交，以后就一直不能编辑和编译。
        project::access::ClearBusyFlags();
        guard::Run([&] { point.Return(); });
        char message[200];
        std::snprintf(message, sizeof(message), "编译中 IDE 内部出错（0x%08lX）", exception);
        outcome.crash = message;
        if (exception == guard::kCppException) {
            outcome.crash += std::string("，") + (entries::TakeSwapFailure() ? entries::kSwapFailed : "可能是内存不足");
        } else {
            project::access::MarkCorrupted();
            outcome.crash += "。" + recovery::CrashAdvice();
        }
    } else if (editor) {
        outcome.jump = host.locate(editor, Field<int>(editor, kCaretRow));
    }
    return outcome;
}

}  // namespace

Target ProjectTarget() {
    try {
        const project::State state = project::GetState();
        if (state.debugging) {
            throw Error("IDE 正在调试运行，请先结束调试再编译，可以先用 debug 停止");
        }
        if (state.read_only) {
            throw Error("工程处于只读状态，不能编译");
        }
        project::CheckWritable();  // 编译会刷新页面，所以和修改一样，先清掉失效的设计器指针
    } catch (const project::Error& error) {
        if (error.brief) {
            throw;  // 交给 MainThread 再试
        }
        throw Error(error.what());
    }
    const int type = At<int>(kProjectType);
    const auto* const info =
        std::ranges::find_if(kTargets, [type](const TargetInfo& each) { return each.project_type == type; });
    if (info == std::end(kTargets)) {
        throw Error("不支持编译这种工程（类型 " + std::to_string(type) + "），只支持 Windows 程序和易模块");
    }
    return info->target;
}

IdeOutcome CompileInIde(const std::string& path, Target target, bool static_link, const Host& host) {
    CheckEntries();
    const TargetInfo& info =
        *std::ranges::find_if(kTargets, [target](const TargetInfo& each) { return each.target == target; });
    const DWORD function = static_link ? info.static_function : info.function;
    if (function == 0) {
        throw Error("易模块没有静态编译，请去掉 static 或者设为 false");
    }
    if (static_link && StartsTarget(LinkIni())) {
        throw Error("易语言目录的 tools\\link.ini 设了链接后动作，会启动编译出的程序。ELinker 只编译不运行，"
                    "请让用户先去掉这个 post_link_action，或者用 static=false 编译");
    }
    BOOL enabled = FALSE;
    host.run_function(FN_IS_FUNC_ENABLED, reinterpret_cast<void*>(function), &enabled);
    if (!enabled) {
        throw Error(std::string("IDE 现在不能") + (static_link ? "静态编译" : "编译") + "成" + info.name);
    }
    return Execute(function, path, host);
}

IdeOutcome RunInIde(const Host& host) {
    CheckEntries();
    debug_run::Watch();
    debug_run::CheckStartable();
    return Execute(FN_COMPILE_AND_RUN, {}, host);
}

}  // namespace compile
