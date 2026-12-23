#include "compile/prompts.h"

#include <tlhelp32.h>

#include <algorithm>
#include <vector>

#include "text.h"

namespace compile {
namespace {

// 链接器没有输出时，IDE 每隔 13 秒问一次要不要终止。链接大工程本来就慢，所以先等，总共超过这么久才放弃。
constexpr ULONGLONG kLinkLimit = 10 * 60 * 1000;
// 它开着对话框时，没有人点就永远不会结束。留一点时间给坐在电脑前的用户，然后终止它。
// 例如 link.ini 里的 echo.exe 找不到核心支持库时会弹错误框，这时程序其实早就链接好了。
constexpr ULONGLONG kDialogLimit = 45 * 1000;

bool Contains(std::string_view text, std::wstring_view part) {
    return text.find(ToGbk(part)) != std::string_view::npos;
}

bool StartedSince(DWORD id, const FILETIME& since) {
    const HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, id);
    FILETIME created{}, unused;
    const bool known = process && GetProcessTimes(process, &created, &unused, &unused, &unused);
    if (process) {
        CloseHandle(process);
    }
    return known && CompareFileTime(&created, &since) >= 0;
}

}  // namespace

Answer Decide(std::string_view text, UINT type, ULONGLONG elapsed_ms, ULONGLONG dialog_ms) {
    constexpr Answer kYes{IDYES, "是", true};
    constexpr Answer kNo{IDNO, "否", true};
    // tools\link.dll：链接器，或者用户在 link.ini 里设的链接后动作，长时间没有响应。
    if (Contains(text, L"长时间无响应")) {
        return elapsed_ms < kLinkLimit && dialog_ms < kDialogLimit ? kNo : kYes;
    }
    // tools\link.dll：链接错误超过 30 条，问要不要中止。继续也不会成功。
    if (Contains(text, L"是否中止链接")) {
        return kYes;
    }
    // 易模块编译成功后，问要不要复制到系统模块目录。那会改动用户的易语言目录。
    if (Contains(text, L"复制进系统模块库目录")) {
        return kNo;
    }
    // 引用的易模块文件变了，问要不要更新工程里的引用信息。那会改动工程；答“否”时 IDE 不编译。
    if (Contains(text, L"需要更新其引用信息")) {
        return kNo;
    }
    switch (type & MB_TYPEMASK) {
        case MB_OK:
            return {IDOK, "确定", true};  // 只是告知，没有选择
        case MB_YESNO:
        case MB_YESNOCANCEL:
            return {IDNO, "否", false};
        case MB_ABORTRETRYIGNORE:
            return {IDABORT, "中止", false};
        default:
            return {IDCANCEL, "取消", false};
    }
}

std::wstring DialogText(HWND dialog) {
    std::wstring text;
    const auto append = [&text](HWND window) {
        wchar_t part[500];
        if (GetWindowTextW(window, part, static_cast<int>(std::size(part)))) {
            text += text.empty() ? L"" : L"\n";
            text += part;
        }
    };
    append(dialog);
    for (HWND child = GetWindow(dialog, GW_CHILD); child; child = GetWindow(child, GW_HWNDNEXT)) {
        append(child);
    }
    return text;
}

std::wstring ChildDialog(const FILETIME& since) {
    std::vector<PROCESSENTRY32W> all;
    const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    for (BOOL more = Process32FirstW(snapshot, &entry); more; more = Process32NextW(snapshot, &entry)) {
        all.push_back(entry);
    }
    CloseHandle(snapshot);
    // 第一个是本进程，后面是它启动的程序，以及那些程序再启动的（链接后动作常用 cmd.exe /c）。
    std::vector<DWORD> family{GetCurrentProcessId()};
    for (std::size_t i = 0; i < family.size(); ++i) {
        for (const PROCESSENTRY32W& each : all) {
            // 更早启动的连同它后来启动的程序一起不算。
            if (each.th32ParentProcessID == family[i] && std::ranges::find(family, each.th32ProcessID) == family.end() &&
                StartedSince(each.th32ProcessID, since)) {
                family.push_back(each.th32ProcessID);
            }
        }
    }
    // 对话框的窗口类是 #32770，消息框也是。
    for (HWND window = nullptr; (window = FindWindowExW(nullptr, window, L"#32770", nullptr)) != nullptr;) {
        DWORD id = 0;
        GetWindowThreadProcessId(window, &id);
        if (!IsWindowVisible(window) || std::find(family.begin() + 1, family.end(), id) == family.end()) {
            continue;
        }
        return std::ranges::find(all, id, &PROCESSENTRY32W::th32ProcessID)->szExeFile + (L"\n" + DialogText(window));
    }
    return {};
}

}  // namespace compile
