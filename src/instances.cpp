#include "instances.h"

#include <atomic>
#include <cstdlib>
#include <cwchar>
#include <exception>
#include <utility>

#include "app_data.h"
#include "module.h"
#include "text.h"

namespace instances {
namespace {

constexpr wchar_t kWindowClass[] = L"ELinkerInstance";
constexpr int kDefaultPort = 19300;

// 窗口的附加数据，别的进程可以直接读，不用发消息。
constexpr int kPorts = 0;                     // 低 16 位是自己的端口，高 16 位是共用端口；0 表示还没准备好
constexpr int kIdeWindow = sizeof(LONG);
constexpr int kCompiling = 2 * sizeof(LONG);  // 不为 0 表示正在编译
constexpr int kListener = 3 * sizeof(LONG);   // 监听共用端口的套接字，0 表示没有
constexpr int kExtraBytes = 4 * sizeof(LONG);
static_assert(sizeof(HWND) == sizeof(LONG));

int ReadSharedPort() {
    wchar_t text[8]{};
    const DWORD size = GetEnvironmentVariableW(L"ELINKER_FIRST_PORT", text, ARRAYSIZE(text));
    const int port = size < ARRAYSIZE(text) ? std::atoi(ToUtf8(text).c_str()) : 0;
    return port >= 1024 && port <= 65536 - kPortCount ? port : kDefaultPort;
}

// 所有仅消息窗口的上级，一个桌面只有一个，一直都在。
// 只能从自己的窗口去问：别人的进程可能正在退出，问到的是空的。登记自己的时候记下来。
std::atomic<HWND> g_message_root = nullptr;

HWND MessageRoot() {
    if (!g_message_root) {  // 本进程没有登记过，临时建一个来问
        const HWND own = CreateWindowExW(0, L"STATIC", nullptr, 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, ThisModule(), nullptr);
        g_message_root = GetAncestor(own, GA_PARENT);
        DestroyWindow(own);
    }
    return g_message_root;
}

BOOL CALLBACK AddRegistered(HWND window, LPARAM found) {
    wchar_t name[ARRAYSIZE(kWindowClass) + 1];  // 多一个字，更长的类名截断后才不会相等
    // 仅消息窗口有几百个，先比附加数据的大小：取它比取类名快得多。
    if (GetClassLongW(window, GCL_CBWNDEXTRA) == kExtraBytes && GetClassNameW(window, name, ARRAYSIZE(name)) != 0 &&
        std::wcscmp(name, kWindowClass) == 0) {
        reinterpret_cast<std::vector<HWND>*>(found)->push_back(window);
    }
    return TRUE;
}

// 登记的全部窗口。
// 不能用 FindWindowExW 一个接一个往后找：刚找到的那个正好在销毁，后面的就全漏了，而且正常销毁时错误码是 0，
// 和找完了分不清（2026-12-27 实测）。EnumChildWindows 由系统一次取出整份，别的窗口没了不影响其余的。
std::vector<HWND> RegisteredWindows() {
    std::vector<HWND> found;
    if (const HWND root = MessageRoot()) {  // 传空的会变成枚举桌面上的窗口
        EnumChildWindows(root, AddRegistered, reinterpret_cast<LPARAM>(&found));
    }
    return found;
}

DWORD ProcessOf(HWND window) {
    DWORD process = 0;
    GetWindowThreadProcessId(window, &process);
    return process;
}

void MarkCompiling(LONG compiling) {
    for (const HWND window : RegisteredWindows()) {
        if (ProcessOf(window) == GetCurrentProcessId()) {
            SetWindowLongW(window, kCompiling, compiling);
        }
    }
}

}  // namespace

int SharedPort() {
    static const int port = ReadSharedPort();
    return port;
}

std::vector<Instance> List() {
    std::vector<Instance> found;
    for (const HWND window : RegisteredWindows()) {
        const LONG ports = GetWindowLongW(window, kPorts);
        const Instance instance{window, ProcessOf(window), reinterpret_cast<HWND>(GetWindowLongW(window, kIdeWindow)),
                                LOWORD(ports), GetWindowLongW(window, kCompiling) != 0};
        if (HIWORD(ports) == SharedPort() && instance.process_id != 0) {
            found.push_back(instance);
        }
    }
    return found;
}

std::uintptr_t Listener(const Instance& instance) {
    const auto listener = static_cast<std::uintptr_t>(GetWindowLongW(instance.window, kListener));
    return ProcessOf(instance.window) == instance.process_id ? listener : 0;  // 窗口没了，编号可能又给了别人
}

void NotifyWaiting() {
    for (const Instance& each : List()) {
        if (Listener(each) == 0) {
            PostMessageW(each.window, Registration::kNotify, 0, 0);
        }
    }
}

std::wstring WindowTitle(HWND window) {
    std::wstring title(1024, L'\0');  // 路径最多 260 字，加上页面标题也远远不到
    title.resize(static_cast<std::size_t>(InternalGetWindowText(window, title.data(), static_cast<int>(title.size()))));
    return title;
}

CompilingMark::CompilingMark() {
    MarkCompiling(1);
}

CompilingMark::~CompilingMark() {
    MarkCompiling(0);
}

Registration::Registration(HWND ide_window, std::function<void()> on_notify) : on_notify_(std::move(on_notify)) {
    WNDCLASSW window_class{};
    window_class.lpfnWndProc = WindowProc;
    window_class.cbWndExtra = kExtraBytes;
    window_class.hInstance = ThisModule();
    window_class.lpszClassName = kWindowClass;
    RegisterClassW(&window_class);
    window_ = CreateWindowExW(0, kWindowClass, nullptr, 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, window_class.hInstance, nullptr);
    g_message_root = GetAncestor(window_, GA_PARENT);
    SetWindowLongW(window_, GWLP_USERDATA, reinterpret_cast<LONG>(this));
    SetWindowLongW(window_, kIdeWindow, reinterpret_cast<LONG>(ide_window));
}

Registration::~Registration() {
    DestroyWindow(window_);
    UnregisterClassW(kWindowClass, ThisModule());
}

void Registration::Announce(int port) const {
    SetWindowLongW(window_, kPorts, MAKELONG(port, SharedPort()));
}

void Registration::Publish(std::uintptr_t listener) const {
    SetWindowLongW(window_, kListener, static_cast<LONG>(listener));
    NotifyWaiting();
}

LRESULT CALLBACK Registration::WindowProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    if (message == kNotify) {
        try {
            reinterpret_cast<const Registration*>(GetWindowLongW(window, GWLP_USERDATA))->on_notify_();
        } catch (const std::exception& error) {  // 例如建不了线程。不能让它穿过系统的回调
            Log(L"处理别的易语言的通知时出错：" + FromUtf8(error.what()));
        }
        return 0;
    }
    return DefWindowProcW(window, message, wparam, lparam);
}

}  // namespace instances
