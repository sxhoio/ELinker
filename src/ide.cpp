#include "ide.h"

namespace {

PFN_NOTIFY_SYS g_notify = nullptr;

// 执行 IDE 的一项功能，由它填写一个整数。IDE 没有处理时返回空。
std::optional<int> QueryInt(DWORD function) {
    int value = 0;
    return ide::RunFunction(function, &value, nullptr) ? std::optional(value) : std::nullopt;
}

}  // namespace

namespace ide {

void SetNotify(PFN_NOTIFY_SYS notify) {
    g_notify = notify;
}

HWND MainWindow() {
    return g_notify ? reinterpret_cast<HWND>(g_notify(NES_GET_MAIN_HWND, 0, 0)) : nullptr;
}

bool RunFunction(DWORD function, void* param1, void* param2) {
    DWORD params[2] = {reinterpret_cast<DWORD>(param1), reinterpret_cast<DWORD>(param2)};
    return g_notify(NES_RUN_FUNC, function, reinterpret_cast<DWORD>(params)) != 0;
}

std::wstring WindowTitle(HWND window) {
    std::wstring title(static_cast<size_t>(GetWindowTextLengthW(window)) + 1, L'\0');
    title.resize(static_cast<size_t>(GetWindowTextW(window, title.data(), static_cast<int>(title.size()))));
    return title;
}

std::optional<Page> CurrentPage() {
    const HWND client = FindWindowExW(MainWindow(), nullptr, L"MDIClient", nullptr);
    const HWND active = reinterpret_cast<HWND>(SendMessageW(client, WM_MDIGETACTIVE, 0, 0));
    if (!active) {
        return std::nullopt;
    }
    return Page{QueryInt(FN_GET_ACTIVE_WND_TYPE).value_or(0), WindowTitle(active), QueryInt(FN_GET_CARET_ROW_INDEX),
                QueryInt(FN_GET_CARET_COL_INDEX)};
}

bool IsWorkBar(HWND window) {
    // 底部的状态夹也有 1000 号页签控件，所以两个都要核对。
    return GetDlgItem(window, kWorkBarTabIds[0]) && GetDlgItem(window, kWorkBarTabIds[1]);
}

HWND FindWorkBar() {
    HWND found = nullptr;
    EnumChildWindows(
        MainWindow(),
        [](HWND window, LPARAM result) -> BOOL {
            if (!IsWorkBar(window)) {
                return TRUE;
            }
            *reinterpret_cast<HWND*>(result) = window;
            return FALSE;
        },
        reinterpret_cast<LPARAM>(&found));
    return found;
}

void ToggleWorkBar() {
    RunFunction(FN_SWITCH_WORK_BAR, nullptr, nullptr);
}

}  // namespace ide
