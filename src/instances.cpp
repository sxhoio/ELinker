#include "instances.h"

#include <cstdlib>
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

// 对登记的每个窗口调用 visit。刚查到的窗口正好没了，就没法从它往后找，这时返回 false。
template <class Visit>
bool ForEachWindow(Visit visit) {
    SetLastError(NO_ERROR);
    for (HWND window = nullptr; (window = FindWindowExW(HWND_MESSAGE, window, kWindowClass, nullptr)) != nullptr;) {
        visit(window);
        SetLastError(NO_ERROR);
    }
    return GetLastError() != ERROR_INVALID_WINDOW_HANDLE;
}

DWORD ProcessOf(HWND window) {
    DWORD process = 0;
    GetWindowThreadProcessId(window, &process);
    return process;
}

void MarkCompiling(LONG compiling) {
    ForEachWindow([&](HWND window) {
        if (ProcessOf(window) == GetCurrentProcessId()) {
            SetWindowLongW(window, kCompiling, compiling);
        }
    });
}

}  // namespace

int SharedPort() {
    static const int port = ReadSharedPort();
    return port;
}

std::vector<Instance> List() {
    std::vector<Instance> found;
    for (int attempt = 0; attempt < 5; ++attempt) {
        found.clear();
        const bool complete = ForEachWindow([&](HWND window) {
            const LONG ports = GetWindowLongW(window, kPorts);
            const Instance instance{window, ProcessOf(window), reinterpret_cast<HWND>(GetWindowLongW(window, kIdeWindow)),
                                    LOWORD(ports), GetWindowLongW(window, kCompiling) != 0};
            if (HIWORD(ports) == SharedPort() && instance.process_id != 0) {
                found.push_back(instance);
            }
        });
        if (complete) {
            break;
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
