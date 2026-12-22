#include "quiet_trees.h"

#include <windows.h>
#include <commctrl.h>

#include <algorithm>
#include <iterator>

#include "ide.h"
#include "module.h"

namespace {

using NotifyWinEventFunction = void(WINAPI*)(DWORD event, HWND window, LONG object, LONG child);

NotifyWinEventFunction* g_slot = nullptr;  // comctl32 存放 NotifyWinEvent 地址的变量；空表示没有装上
NotifyWinEventFunction g_notify = nullptr;
HWND g_trees[std::size(ide::kWorkBarTreeIds)] = {};  // 已经认出来的树
HWND g_other = nullptr;                              // 最近一个确认不是的窗口，免得对它反复判断

// 树的第一个节点事件到来时当场认出它，之后只比较句柄。
bool IsQuietTree(HWND window) {
    for (const HWND tree : g_trees) {
        if (window == tree) {
            return true;
        }
    }
    if (window == g_other) {
        return false;
    }
    const int id = GetDlgCtrlID(window);
    for (size_t i = 0; i < std::size(g_trees); ++i) {
        if (id == ide::kWorkBarTreeIds[i] && ide::IsWorkBar(GetParent(GetParent(window)))) {
            g_trees[i] = window;
            return true;
        }
    }
    g_other = window;
    return false;
}

// 代替 comctl32 调用的 NotifyWinEvent。会被调用上万次，也可能来自其他线程的控件。
void WINAPI OnNotifyWinEvent(DWORD event, HWND window, LONG object, LONG child) {
    const bool is_item = child != CHILDID_SELF && (event == EVENT_OBJECT_CREATE || event == EVENT_OBJECT_DESTROY);
    if (is_item && g_slot && IsQuietTree(window)) {
        return;
    }
    g_notify(event, window, object, child);
}

// comctl32 5.82 不直接导入 NotifyWinEvent，而是第一次用到时取得地址，存进自己的一个变量，
// 所有控件都经过它。找到这个变量就能只改控件库这一处，不动任何代码，也不影响其他模块。
// IDE 没有清单文件，用的就是这个版本。
NotifyWinEventFunction* FindSlot() {
    WNDCLASSW tree_class;
    HMODULE comctl32 = nullptr;
    if (!GetClassInfoW(nullptr, WC_TREEVIEWW, &tree_class) ||
        !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(tree_class.lpfnWndProc), &comctl32)) {
        return nullptr;
    }
    const auto notify =
        reinterpret_cast<NotifyWinEventFunction>(GetProcAddress(GetModuleHandleW(L"user32.dll"), "NotifyWinEvent"));

    auto* const base = reinterpret_cast<BYTE*>(comctl32);
    const auto* const header =
        reinterpret_cast<const IMAGE_NT_HEADERS*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
    NotifyWinEventFunction* found = nullptr;
    const IMAGE_SECTION_HEADER* section = IMAGE_FIRST_SECTION(header);
    for (WORD i = 0; i < header->FileHeader.NumberOfSections; ++i, ++section) {
        if (!(section->Characteristics & IMAGE_SCN_MEM_WRITE)) {
            continue;
        }
        auto* const values = reinterpret_cast<NotifyWinEventFunction*>(base + section->VirtualAddress);
        for (DWORD k = 0; k < section->Misc.VirtualSize / sizeof(*values); ++k) {
            if (values[k] == notify) {
                if (found) {
                    return nullptr;  // 不止一处，和预期不同
                }
                found = &values[k];
            }
        }
    }
    return found;
}

// IDE 卸载支持库前总会先通知，这里再保险一次：无论如何都不能把指向本模块的地址留下。
const struct RemoveOnUnload {
    ~RemoveOnUnload() { quiet_trees::Remove(); }
} g_remove_on_unload;

}  // namespace

void quiet_trees::Install() {
    if (g_slot) {
        return;
    }
    if (NotifyWinEventFunction* const slot = FindSlot()) {
        g_notify = *slot;
        g_slot = slot;
        *slot = OnNotifyWinEvent;
    }
}

void quiet_trees::Remove() {
    if (!g_slot) {
        return;
    }
    if (*g_slot == OnNotifyWinEvent) {
        *g_slot = g_notify;
    } else {
        // 有人在我们之后也换了它，手里留着我们的地址。让本模块一直留在进程里，只转发，不再过滤。
        HMODULE module;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                           reinterpret_cast<LPCWSTR>(&OnNotifyWinEvent), &module);
    }
    g_slot = nullptr;
    std::fill(std::begin(g_trees), std::end(g_trees), nullptr);
    g_other = nullptr;
}
