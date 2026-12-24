// 扮演 IDE 加载真正的 ELinker.fne，走一遍完整的生命周期。
// 用法：plugin_test <ELinker.fne 的路径>
#include "http_client.h"

#include <epl_sdk.h>
#include <commctrl.h>
#include <detours.h>
#include <shellapi.h>
#include <tlhelp32.h>
#include <winhttp.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <map>
#include <mutex>
#include <fstream>
#include <thread>
#include <utility>
#include <vector>

#include "check.h"

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
namespace fs = std::filesystem;

namespace {

HWND g_frame = nullptr;
std::atomic<int> g_functions = 0;  // IDE 功能被调用的次数

INT WINAPI Notify(INT message, DWORD param1, DWORD param2) {
    if (message == NES_GET_MAIN_HWND) {
        return reinterpret_cast<INT>(g_frame);
    }
    if (message == NES_RUN_FUNC) {
        ++g_functions;
        int* const value = *reinterpret_cast<int**>(param2);
        switch (param1) {
            case FN_GET_ACTIVE_WND_TYPE: *value = 1; return TRUE;
            case FN_GET_CARET_ROW_INDEX: *value = 12; return TRUE;
            default: return FALSE;  // 列号取不到
        }
    }
    return 0;
}

int g_ide_page = -1;         // 扮演 IDE：最近一次切换页签时，看到选中的是第几个
int g_neighbor_index = -1;   // 扮演别的插件：它的页签插入时得到的序号
bool g_neighbor_shown = false;  // 它的页面有没有显示

// 工作夹收到切换通知时，IDE 和别的插件都是问页签控件当前选中哪个，再决定显示或隐藏自己的页面。
LRESULT CALLBACK WatchSelection(HWND window, UINT message, WPARAM wparam, LPARAM lparam, UINT_PTR, DWORD_PTR) {
    if (message == WM_NOTIFY && reinterpret_cast<const NMHDR*>(lparam)->code == TCN_SELCHANGE) {
        g_ide_page = TabCtrl_GetCurSel(reinterpret_cast<const NMHDR*>(lparam)->hwndFrom);
        g_neighbor_shown = g_ide_page == g_neighbor_index;
    }
    return DefSubclassProc(window, message, wparam, lparam);
}

int AddTab(HWND tab, const wchar_t* text) {
    TCITEMW item{};
    item.mask = TCIF_TEXT;
    item.pszText = const_cast<wchar_t*>(text);
    return static_cast<int>(SendMessageW(tab, TCM_INSERTITEMW, static_cast<WPARAM>(TabCtrl_GetItemCount(tab)),
                                         reinterpret_cast<LPARAM>(&item)));
}

void SelectTab(HWND tab, int index) {
    TabCtrl_SetCurSel(tab, index);
    NMHDR notify{tab, static_cast<UINT_PTR>(GetDlgCtrlID(tab)), static_cast<UINT>(TCN_SELCHANGE)};
    SendMessageW(GetParent(tab), WM_NOTIFY, notify.idFrom, reinterpret_cast<LPARAM>(&notify));
}

void PumpFor(std::chrono::milliseconds duration) {
    for (const auto end = Clock::now() + duration; Clock::now() < end; Sleep(1)) {
        MSG message;
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&message);
    }
}

// 像读屏软件那样监听本进程的系统事件，数每个窗口增删了多少个节点。
std::map<HWND, int> g_item_events;

void CALLBACK CountItemEvent(HWINEVENTHOOK, DWORD, HWND window, LONG, LONG child, DWORD, DWORD) {
    g_item_events[window] += child != CHILDID_SELF;
}

// 执行 work 期间，一个窗口发出的节点增删事件数。
template <class Work>
int ItemEvents(HWND window, Work work) {
    g_item_events.clear();
    work();
    PumpFor(50ms);  // 事件是经消息队列送来的
    return g_item_events[window];
}

void AddNodes(HWND tree, int count) {
    TVINSERTSTRUCTW item{};
    item.hInsertAfter = TVI_LAST;
    item.item.mask = TVIF_TEXT;
    item.item.pszText = const_cast<wchar_t*>(L"节点");
    for (int i = 0; i < count; ++i) SendMessageW(tree, TVM_INSERTITEMW, 0, reinterpret_cast<LPARAM>(&item));
}

// 左侧工作夹：和 IDE 一样是个对话框，里面有两个页签控件，各有 IDE 自己的 3 个页签。
// 当前那个里面有“支持库”树和“程序”树。
HWND CreateWorkBar() {
    const auto create = [](const wchar_t* class_name, DWORD style, HWND parent, int id) {
        return CreateWindowW(class_name, L"", WS_CHILD | style, 0, 0, 230, 300, parent,
                             reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), nullptr, nullptr);
    };
    const HWND bar = create(reinterpret_cast<const wchar_t*>(WC_DIALOG), WS_VISIBLE, g_frame, 0);
    const HWND tab = create(WC_TABCONTROLW, WS_VISIBLE | WS_TABSTOP, bar, 1000);
    for (const HWND control : {tab, create(WC_TABCONTROLW, WS_TABSTOP, bar, 1002)}) {
        for (const wchar_t* text : {L"支持库", L"程序", L"属性"}) AddTab(control, text);
    }
    SetWindowSubclass(bar, WatchSelection, 1, 0);
    for (const int id : {1022, 1019}) create(WC_TREEVIEWW, WS_VISIBLE, tab, id);
    return bar;
}

// 和 IDE 一样的窗口结构：主窗口里有 MDIClient，里面有一个页面。
void CreateIdeWindows(const std::wstring& title) {
    g_frame = CreateWindowW(L"STATIC", title.c_str(), WS_OVERLAPPEDWINDOW, 0, 0, 300, 200, nullptr, nullptr, nullptr, nullptr);
    CLIENTCREATESTRUCT client{nullptr, 50000};
    const HWND mdi = CreateWindowW(L"MDICLIENT", nullptr, WS_CHILD | WS_VISIBLE, 0, 0, 300, 200, g_frame, nullptr, nullptr, &client);
    WNDCLASSW page_class{};
    page_class.lpfnWndProc = DefMDIChildProcW;
    page_class.lpszClassName = L"TestPage";
    RegisterClassW(&page_class);
    CreateMDIWindowW(L"TestPage", L"程序集: 测试", WS_VISIBLE, 0, 0, 100, 100, mdi, nullptr, 0);
}

// 属于插件的线程数，按起始地址判断。系统加载 DLL 时也会临时开自己的线程，不能只数总数。
int CountPluginThreads() {
    using NtQueryInformationThreadFn = LONG(WINAPI*)(HANDLE, int, void*, ULONG, ULONG*);
    static const auto query = reinterpret_cast<NtQueryInformationThreadFn>(
        reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationThread")));
    const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    THREADENTRY32 entry{sizeof(entry)};
    int count = 0;
    for (BOOL more = Thread32First(snapshot, &entry); more; more = Thread32Next(snapshot, &entry)) {
        if (entry.th32OwnerProcessID != GetCurrentProcessId()) continue;
        const HANDLE thread = OpenThread(THREAD_QUERY_INFORMATION, FALSE, entry.th32ThreadID);
        void* start = nullptr;
        query(thread, 9 /* ThreadQuerySetWin32StartAddress */, &start, sizeof(start), nullptr);
        CloseHandle(thread);
        HMODULE module = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           static_cast<const wchar_t*>(start), &module);
        count += module && module == GetModuleHandleW(L"ELinker.fne");
    }
    CloseHandle(snapshot);
    return count;
}

// 后台线程做完就退出，最多等它 2 秒。
bool PluginThreadsAtMost(int limit) {
    for (int i = 0; i < 200 && CountPluginThreads() > limit; ++i) {
        Sleep(10);
    }
    return CountPluginThreads() <= limit;
}

// 在工作线程里调用工具，主线程按 pump 决定要不要处理消息。
Reply CallWhile(int port, const std::string& tool, bool pump) {
    Reply reply;
    std::atomic<bool> done = false;
    std::thread worker([&] {
        reply = CallTool(port, tool);
        done = true;
    });
    while (!done) {
        MSG message;
        while (pump && PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&message);
        Sleep(1);
    }
    worker.join();
    return reply;
}

// 端口段的第一个是共用端口。启动是异步的，先等一会儿。没有时返回 0。
int FindPort() {
    PumpFor(300ms);
    for (int port = TestData::first_port; port < TestData::first_port + 20; ++port) {
        if (!CanConnect(port)) continue;
        const auto json = CallWhile(port, "get_current_eide_info", true).Json();
        if (json.is_object() && json.value("/result/structuredContent/pid"_json_pointer, 0u) == GetCurrentProcessId()) return port;
    }
    return 0;
}

// 测试里不能真的联网，也不能打开用户的浏览器：拦住这两个系统函数，只记下来。
std::atomic<int> g_web_requests = 0;
std::mutex g_opened_mutex;
std::vector<std::wstring> g_opened;

BOOL WINAPI BlockedSendRequest(HINTERNET, LPCWSTR, DWORD, LPVOID, DWORD, DWORD, DWORD_PTR) {
    ++g_web_requests;
    SetLastError(ERROR_WINHTTP_NAME_NOT_RESOLVED);
    return FALSE;
}

HINSTANCE WINAPI RecordShellExecute(HWND, LPCWSTR, LPCWSTR target, LPCWSTR, LPCWSTR, INT) {
    const std::lock_guard lock(g_opened_mutex);
    g_opened.push_back(target);
    return reinterpret_cast<HINSTANCE>(33);
}

void BlockOutside() {
    static auto send = reinterpret_cast<decltype(&WinHttpSendRequest)>(
        reinterpret_cast<void*>(GetProcAddress(LoadLibraryW(L"winhttp.dll"), "WinHttpSendRequest")));
    static auto execute = &ShellExecuteW;
    DetourTransactionBegin();
    DetourAttach(&send, BlockedSendRequest);
    DetourAttach(&execute, RecordShellExecute);
    CHECK(DetourTransactionCommit() == NO_ERROR);
}

struct Library {
    HMODULE module;
    PFN_NOTIFY_LIB notify;

    explicit Library(const wchar_t* path) : module(LoadLibraryW(path)) {
        const auto get_info = reinterpret_cast<PFN_GET_LIB_INFO>(GetProcAddress(module, FUNCNAME_GET_LIB_INFO));
        notify = get_info()->m_pfnNotify;
        notify(NL_SYS_NOTIFY_FUNCTION, reinterpret_cast<DWORD>(&Notify), 0);
    }
};

void TestLifecycle(const wchar_t* path, const std::string& project) {
    Library library(path);
    CHECK(library.notify(NL_IDE_READY, 0, 0) == NR_OK);
    const int port = FindPort();
    CHECK(port != 0);

    // IDE 会重复通知就绪，不能再开一个服务。常驻线程不超过 3 个。
    CHECK(library.notify(NL_IDE_READY, 0, 0) == NR_OK);
    CHECK(FindPort() == port && PluginThreadsAtMost(3));
    CHECK(g_web_requests == 1);  // 第一次启动时自动检查一次更新，连不上也不再试
    CHECK(library.notify(NL_ADD_NEW_ELEMENT, NAN_NEW_SUB, 0) == 0);

    const auto info = CallWhile(port, "get_current_eide_info", true).Json()["result"]["structuredContent"];
    CHECK(info["gateway_port"] == port && info["port"] > port && info["project_path"] == project && info["plugin_version"] == "1.6.1");
    CHECK(info["ide_supported"] == false && info["ide_sha256"].get<std::string>().size() == 64);
    CHECK(info["window_title"].get<std::string>().starts_with("易语言 - "));

    // 停用时要说清是哪一项不符，并带上主程序的 SHA-256，用户才能把信息发回来。
    const auto disabled = CallWhile(port, "list_pages", true).Json()["result"];
    const auto reason = disabled["content"][0]["text"].get<std::string>();
    CHECK(disabled["isError"] == true && reason.find("读写和编译已停用") != std::string::npos);
    CHECK(reason.find(info["ide_sha256"].get<std::string>()) != std::string::npos);

    const auto page = CallWhile(port, "get_current_page_info", true).Json()["result"]["structuredContent"];
    CHECK(page["project_path"] == project && page["open"] == true && page["type"] == "code");
    CHECK(page["title"] == "程序集: 测试" && page["caret_row"] == 12 && page["caret_col"].is_null());

    // 主线程没有响应：约 5 秒后返回，恢复后也不补执行。
    const int functions = g_functions;
    const auto start = Clock::now();
    const auto busy = CallWhile(port, "get_current_page_info", false).Json()["result"];
    const auto elapsed = Clock::now() - start;
    CHECK(busy["isError"] == true && busy["content"][0]["text"].get<std::string>().starts_with("IDE 正在忙"));
    CHECK(elapsed > 4900ms && elapsed < 5500ms);
    PumpFor(500ms);
    CHECK(g_functions == functions);

    // 有请求在等主线程时卸载：不死锁，端口马上释放，线程全部退出。
    std::thread waiting([&] { CallTool(port, "get_current_page_info"); });
    Sleep(200);
    const auto unload = Clock::now();
    CHECK(library.notify(NL_UNLOAD_FROM_IDE, 0, 0) == NR_DELAY_FREE);
    CHECK(Clock::now() - unload < 1s);
    waiting.join();
    CHECK(!CanConnect(port));
    CHECK(library.notify(NL_FREE_LIB_DATA, 0, 0) == NR_OK);
    CHECK(PluginThreadsAtMost(0));
    CHECK(FreeLibrary(library.module) && GetModuleHandleW(L"ELinker.fne") == nullptr);
    PumpFor(100ms);  // 卸载后不能还有消息发到它的窗口

    // 用户取消选择后又选回来。
    Library again(path);
    again.notify(NL_IDE_READY, 0, 0);
    CHECK(FindPort() != 0);  // 不一定是原来的端口：刚才空出来的那一刻，别的 IDE 可能占了它
    again.notify(NL_UNLOAD_FROM_IDE, 0, 0);
    FreeLibrary(again.module);
}

bool IsPageShown(HWND tab) {
    const HWND page = FindWindowExW(tab, nullptr, L"ELinkerSettingsPage", nullptr);
    return page && (GetWindowLongW(page, GWL_STYLE) & WS_VISIBLE);
}

void TestWorkBar(const wchar_t* path) {
    const HWND bar = CreateWorkBar();
    const HWND tab = GetDlgItem(bar, 1000);
    Library library(path);
    library.notify(NL_IDE_READY, 0, 0);
    CHECK(TabCtrl_GetItemCount(tab) == 4 && TabCtrl_GetItemCount(GetDlgItem(bar, 1002)) == 4);
    library.notify(NL_UNLOAD_FROM_IDE, 0, 0);
    CHECK(TabCtrl_GetItemCount(tab) == 3);  // 恢复原样
    DestroyWindow(bar);
    FreeLibrary(library.module);
}

// 工作夹的两棵树增删节点时不发系统事件，其他窗口、其他事件照常。
void TestQuietTrees(const wchar_t* path) {
    const HWINEVENTHOOK hook = SetWinEventHook(EVENT_OBJECT_CREATE, EVENT_OBJECT_DESTROY, nullptr, CountItemEvent,
                                               GetCurrentProcessId(), 0, WINEVENT_OUTOFCONTEXT);
    HWND bar = CreateWorkBar();
    HWND tab = GetDlgItem(bar, 1000);
    // 编号相同但不在工作夹里的树。
    const HWND other = CreateWindowW(WC_TREEVIEWW, L"", WS_CHILD, 0, 0, 9, 9, g_frame, reinterpret_cast<HMENU>(1022),
                                     nullptr, nullptr);
    const auto fill_and_clear = [&](HWND tree) {
        return ItemEvents(tree, [&] {
            AddNodes(tree, 5);
            TreeView_DeleteAllItems(tree);
        });
    };
    constexpr int kAllEvents = 5 + 6;  // 清空时根节点也算一个
    CHECK(fill_and_clear(GetDlgItem(tab, 1022)) == kAllEvents);  // 没有插件时

    Library library(path);  // 一载入就生效，不用等 IDE 就绪
    CHECK(fill_and_clear(GetDlgItem(tab, 1022)) == 0);
    CHECK(fill_and_clear(GetDlgItem(tab, 1019)) == 0);
    CHECK(fill_and_clear(other) == kAllEvents);
    CHECK(ItemEvents(tab, [&] { AddTab(tab, L"新页签"); TabCtrl_DeleteItem(tab, 3); }) == 2);
    CHECK(TreeView_GetCount(GetDlgItem(tab, 1022)) == 0);

    // 重复通知不会装两次；还原后恢复照常。
    library.notify(NL_SYS_NOTIFY_FUNCTION, reinterpret_cast<DWORD>(&Notify), 0);
    library.notify(NL_UNLOAD_FROM_IDE, 0, 0);
    CHECK(fill_and_clear(GetDlgItem(tab, 1022)) == kAllEvents);
    library.notify(NL_FREE_LIB_DATA, 0, 0);

    // 关闭 IDE：窗口先销毁，然后才通知插件卸载。
    library.notify(NL_SYS_NOTIFY_FUNCTION, reinterpret_cast<DWORD>(&Notify), 0);
    const HWND tree = GetDlgItem(tab, 1022);
    AddNodes(tree, 5);
    CHECK(ItemEvents(tree, [&] { DestroyWindow(bar); }) == 0);

    // 没有卸载通知就被卸载，也不能留下指向插件的地址。
    CHECK(FreeLibrary(library.module) && GetModuleHandleW(L"ELinker.fne") == nullptr);
    bar = CreateWorkBar();
    tab = GetDlgItem(bar, 1000);
    CHECK(fill_and_clear(GetDlgItem(tab, 1022)) == kAllEvents);
    DestroyWindow(bar);
    DestroyWindow(other);
    UnhookWinEvent(hook);
}

// 和别的插件的页签共存。它的行为仿照 AutoLinker：记住插入时得到的序号，切换时拿来比较。
void TestNeighborTab(const wchar_t* path) {
    const HWND bar = CreateWorkBar();
    const HWND tab = GetDlgItem(bar, 1000);
    SelectTab(tab, 1);
    Library library(path);
    library.notify(NL_IDE_READY, 0, 0);

    // 它在我们之后插入，也排在我们前面。
    g_neighbor_index = AddTab(tab, L"AI");
    const int ours = TabCtrl_GetItemCount(tab) - 1;
    CHECK(g_neighbor_index == 3 && ours == 4);

    SelectTab(tab, g_neighbor_index);
    CHECK(g_neighbor_shown);
    SelectTab(tab, ours);
    CHECK(!g_neighbor_shown);   // 它收到了通知，收起了自己的页面
    CHECK(g_ide_page == 1);     // IDE 看到的是自己最近那一页，不会存下我们的序号
    CHECK(TabCtrl_GetCurSel(tab) == ours && IsPageShown(tab));
    SelectTab(tab, g_neighbor_index);
    CHECK(g_neighbor_shown && !IsPageShown(tab));

    // 从“工具”菜单打开也一样。
    const auto get_info = reinterpret_cast<PFN_GET_LIB_INFO>(GetProcAddress(library.module, FUNCNAME_GET_LIB_INFO));
    get_info()->m_pfnRunAddInFn(0);
    CHECK(!g_neighbor_shown && IsPageShown(tab));

    // 停在我们的页签上时卸载：回到 IDE 自己的页面，它的序号不变。
    library.notify(NL_UNLOAD_FROM_IDE, 0, 0);
    CHECK(TabCtrl_GetCurSel(tab) == 1 && g_ide_page == 1 && !g_neighbor_shown);
    SelectTab(tab, g_neighbor_index);
    CHECK(g_neighbor_shown && TabCtrl_GetItemCount(tab) == 4);
    g_neighbor_index = -1;
    DestroyWindow(bar);
    FreeLibrary(library.module);
}

// 在设置页面里点每个控件、按每个键，都经过系统的 IsDialogMessage，和 IDE 的消息循环一样。
// 曾经有一处死循环：点“复制”按钮，IDE 永久卡死。
void TestDialogManager(const wchar_t* path) {
    const HWND bar = CreateWorkBar();
    const HWND tab = GetDlgItem(bar, 1000);
    Library library(path);
    library.notify(NL_IDE_READY, 0, 0);
    SelectTab(tab, 3);
    const HWND page = FindWindowExW(tab, nullptr, L"ELinkerSettingsPage", nullptr);
    const HWND menu = GetWindow(page, GW_CHILD);
    const auto dispatch = [&](HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
        MSG msg{window, message, wparam, lparam, 0, {}};
        return IsDialogMessageW(bar, &msg) != FALSE;
    };

    // 选中菜单的一项，焦点放到指定控件上。
    const auto prepare = [&](int section, HWND focus) {
        SendMessageW(menu, LB_SETCURSEL, static_cast<WPARAM>(section), 0);
        SendMessageW(page, WM_COMMAND, MAKEWPARAM(GetDlgCtrlID(menu), LBN_SELCHANGE), reinterpret_cast<LPARAM>(menu));
        SetFocus(focus);
    };

    // 卡死时主线程回不来，由另一个线程报告并结束测试。
    std::atomic<bool> done = false;
    std::thread watchdog([&] {
        for (int i = 0; i < 100 && !done; ++i) Sleep(100);
        if (!done) {
            std::puts("FAIL 对话框管理器死循环");
            ExitProcess(1);
        }
    });

    int buttons = 0;
    for (int section = 0; section < 3; ++section) {
        prepare(section, menu);
        std::vector<HWND> controls;
        for (HWND control = menu; control; control = GetWindow(control, GW_HWNDNEXT)) {
            const LONG style = GetWindowLongW(control, GWL_STYLE);
            if ((style & WS_VISIBLE) && (style & WS_TABSTOP)) controls.push_back(control);
        }
        for (const HWND from : controls) {
            for (const HWND to : controls) {
                prepare(section, from);
                dispatch(to, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(2, 2));
                SendMessageW(to, WM_CANCELMODE, 0, 0);  // 不松开，免得真的复制或打开文件夹
            }
            wchar_t class_name[16];
            GetClassNameW(from, class_name, 16);
            const LONG type = std::wstring_view(class_name) == L"Button" ? GetWindowLongW(from, GWL_STYLE) & BS_TYPEMASK : -1;
            const bool is_push_button = type == BS_PUSHBUTTON;
            const bool is_link = type == BS_OWNERDRAW;
            for (const WPARAM key : {VK_TAB, VK_ESCAPE, VK_LEFT, VK_RIGHT, VK_UP, VK_DOWN, VK_HOME, VK_RETURN, VK_SPACE}) {
                if ((is_push_button || is_link) && (key == VK_RETURN || key == VK_SPACE)) continue;  // 同上
                prepare(section, from);
                dispatch(from, WM_KEYDOWN, key, 1);
                dispatch(from, WM_KEYUP, key, 0xC0000001);
            }
            dispatch(from, WM_SYSCHAR, L'x', 0x20000001);
            if (is_push_button) {
                ++buttons;
                CHECK((GetWindowLongW(from, GWL_STYLE) & BS_TYPEMASK) == BS_PUSHBUTTON);  // 没有被改成默认按钮
            }
        }
        // Tab 键走一圈回到起点。
        prepare(section, menu);
        for (size_t i = 0; i < controls.size(); ++i) dispatch(GetFocus(), WM_KEYDOWN, VK_TAB, 1);
        CHECK(GetFocus() == menu);
    }
    done = true;
    watchdog.join();
    CHECK(buttons == 3 && IsWindow(page));

    library.notify(NL_UNLOAD_FROM_IDE, 0, 0);
    DestroyWindow(bar);
    FreeLibrary(library.module);
}

// 本线程的全部窗口：顶层的（包括隐藏的）、消息窗口，以及它们里面的所有子窗口。
std::vector<HWND> ThreadWindows() {
    std::vector<HWND> windows;
    const auto add = [](HWND window, LPARAM list) -> BOOL {
        reinterpret_cast<std::vector<HWND>*>(list)->push_back(window);
        return TRUE;
    };
    EnumThreadWindows(GetCurrentThreadId(), add, reinterpret_cast<LPARAM>(&windows));
    for (HWND window = nullptr; (window = FindWindowExW(HWND_MESSAGE, window, nullptr, nullptr)) != nullptr;) {
        if (GetWindowThreadProcessId(window, nullptr) == GetCurrentThreadId()) windows.push_back(window);
    }
    for (const HWND top : std::vector(windows)) EnumChildWindows(top, add, reinterpret_cast<LPARAM>(&windows));
    return windows;
}

// 其中由插件创建的，返回它们的窗口类。
std::vector<std::wstring> PluginWindows(HMODULE plugin) {
    std::vector<std::wstring> classes;
    for (const HWND window : ThreadWindows()) {
        if (reinterpret_cast<HMODULE>(GetWindowLongPtrW(window, GWLP_HINSTANCE)) != plugin) continue;
        wchar_t class_name[64];
        GetClassNameW(window, class_name, 64);
        classes.emplace_back(class_name);
    }
    return classes;
}

// 打开过设置页以后卸载，不能留下插件的窗口，也不能留下还挂着插件窗口过程的窗口。
// 曾经留下了提示条：它的所有者是 IDE 主窗口，不随设置页销毁，卸载后收到下一条消息 IDE 就崩溃。
// bar_first：工作夹（连同设置页）先被销毁，主窗口还在。
void TestNothingLeft(const wchar_t* path, const fs::path& data, bool bar_first) {
    std::ofstream(data / "config.json") << R"({"check_updates": false})";
    const HWND bar = CreateWorkBar();
    const HWND tab = GetDlgItem(bar, 1000);
    Library library(path);
    library.notify(NL_IDE_READY, 0, 0);
    SelectTab(tab, 3);
    const HWND page = FindWindowExW(tab, nullptr, L"ELinkerSettingsPage", nullptr);
    const HWND menu = GetWindow(page, GW_CHILD);
    for (const WPARAM section : {1, 2, 0}) {
        SendMessageW(menu, LB_SETCURSEL, section, 0);
        SendMessageW(page, WM_COMMAND, MAKEWPARAM(GetDlgCtrlID(menu), LBN_SELCHANGE), reinterpret_cast<LPARAM>(menu));
        PumpFor(50ms);
    }
    const auto before = PluginWindows(library.module);
    const auto has = [&](const wchar_t* class_name) { return std::ranges::count(before, std::wstring(class_name)) == 1; };
    CHECK(has(L"ELinkerSettingsPage") && has(L"ELinkerMainThread") && has(L"ELinkerInstance") && has(TOOLTIPS_CLASSW));

    if (bar_first) DestroyWindow(bar);
    library.notify(NL_UNLOAD_FROM_IDE, 0, 0);
    const auto left = PluginWindows(library.module);
    for (const std::wstring& class_name : left) std::printf("     留下了 %ls\n", class_name.c_str());
    CHECK(left.empty());
    library.notify(NL_FREE_LIB_DATA, 0, 0);
    CHECK(PluginThreadsAtMost(0));
    CHECK(FreeLibrary(library.module) && GetModuleHandleW(L"ELinker.fne") == nullptr);

    // IDE 自己的窗口上也不能还挂着：现在给每个窗口发消息，挂着的会跳进没有了的代码。
    if (left.empty()) {
        for (const HWND window : ThreadWindows()) SendMessageW(window, WM_NULL, 0, 0);
        PumpFor(50ms);
    }
    if (!bar_first) DestroyWindow(bar);
}

std::wstring TextOf(HWND window) {
    wchar_t text[256];
    GetWindowTextW(window, text, 256);
    return text;
}

// “关于”里的链接和检查更新。
void TestAbout(const wchar_t* path, const fs::path& data) {
    std::ofstream(data / "config.json") << R"({"check_updates": false, "latest_version": "9.9"})";
    // 页面看不见时不更新，所以要真的显示出来，放在屏幕外面，不进任务栏。
    SetWindowLongW(g_frame, GWL_EXSTYLE, WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE);
    SetWindowPos(g_frame, nullptr, -9000, -9000, 300, 500, SWP_NOACTIVATE | SWP_NOZORDER | SWP_SHOWWINDOW);
    const HWND bar = CreateWorkBar();
    const HWND tab = GetDlgItem(bar, 1000);
    Library library(path);
    g_web_requests = 0;
    library.notify(NL_IDE_READY, 0, 0);
    SelectTab(tab, 3);
    const HWND page = FindWindowExW(tab, nullptr, L"ELinkerSettingsPage", nullptr);
    const HWND menu = GetWindow(page, GW_CHILD);
    PumpFor(300ms);
    const auto find = [&](const wchar_t* text) -> HWND {
        for (HWND control = menu; control; control = GetWindow(control, GW_HWNDNEXT)) {
            if (TextOf(control) == text && (GetWindowLongW(control, GWL_STYLE) & WS_VISIBLE)) return control;
        }
        return nullptr;
    };
    // 这个程序不是易语言，“状态”里要说明停用的原因，并且能复制。
    CHECK(find(L"复制这段话"));
    wchar_t item[64];
    SendMessageW(menu, LB_GETTEXT, 2, reinterpret_cast<LPARAM>(item));
    CHECK(std::wstring_view(item) == L"关于（有新版本）" && SendMessageW(menu, LB_GETCURSEL, 0, 0) == 0);
    SendMessageW(menu, LB_SETCURSEL, 2, 0);
    SendMessageW(page, WM_COMMAND, MAKEWPARAM(GetDlgCtrlID(menu), LBN_SELCHANGE), reinterpret_cast<LPARAM>(menu));

    const auto click = [&](HWND control) {
        for (const UINT message : {WM_LBUTTONDOWN, WM_LBUTTONUP}) {
            MSG msg{control, message, message == WM_LBUTTONDOWN ? MK_LBUTTON : 0u, MAKELPARAM(3, 3), 0, {}};
            IsDialogMessageW(bar, &msg);
        }
        PumpFor(300ms);
    };
    const auto opened = [&] {
        const std::lock_guard lock(g_opened_mutex);
        return std::exchange(g_opened, {});
    };
    using Targets = std::vector<std::wstring>;
    const HWND home = find(L"github.com/sxhoio/ELinker");
    CHECK(home && opened().empty());
    click(home);
    CHECK(opened() == Targets{L"https://github.com/sxhoio/ELinker"});
    for (const WPARAM key : {VK_RETURN, VK_SPACE}) {
        SetFocus(home);
        MSG down{home, WM_KEYDOWN, key, 1, 0, {}};
        MSG up{home, WM_KEYUP, key, static_cast<LPARAM>(0xC0000001), 0, {}};
        IsDialogMessageW(bar, &down);
        IsDialogMessageW(bar, &up);
        PumpFor(300ms);
        CHECK(opened() == Targets{L"https://github.com/sxhoio/ELinker"});
    }
    CHECK(SendMessageW(page, WM_SETCURSOR, reinterpret_cast<WPARAM>(home), MAKELPARAM(HTCLIENT, WM_MOUSEMOVE)) == TRUE);

    // 关掉了自动检查，但上次查到的新版本还显示着。点了才联网，失败后可以打开发布页，也可以再试。
    CHECK(g_web_requests == 0 && !find(L"打开发布页"));
    const HWND update = find(L"更新到 9.9");
    CHECK(update != nullptr);
    click(update);
    CHECK(g_web_requests == 1 && find(L"更新到 9.9") == update && IsWindowEnabled(update) && GetFocus() == update);
    CHECK(find(L"找不到 GitHub 的地址，请检查网络"));
    click(find(L"打开发布页"));
    CHECK(opened() == Targets{L"https://github.com/sxhoio/ELinker/releases/latest"});

    // 复选框只改自己那一项。
    const HWND box = find(L"每天自动检查更新");
    CHECK(box && SendMessageW(box, BM_GETCHECK, 0, 0) == BST_UNCHECKED);
    click(box);
    std::string config;
    std::getline(std::ifstream(data / "config.json"), config);
    CHECK(config.find(R"("check_updates":true)") != std::string::npos && config.find("9.9") != std::string::npos);

    // 允许 AI 保存工程：默认不勾，在“状态”里，键盘和鼠标都能改，重新显示时以磁盘上的设置为准。
    const auto read_config = [&] {
        std::string text;
        std::getline(std::ifstream(data / "config.json"), text);
        return text;
    };
    const HWND list = GetWindow(page, GW_CHILD);
    const auto select = [&](WPARAM section) {
        SendMessageW(list, LB_SETCURSEL, section, 0);
        SendMessageW(page, WM_COMMAND, MAKEWPARAM(GetDlgCtrlID(list), LBN_SELCHANGE), reinterpret_cast<LPARAM>(list));
        PumpFor(300ms);
    };
    select(0);
    const HWND allow = find(L"允许 AI 工具连接");
    const HWND save = find(L"允许 AI 保存工程");
    CHECK(allow && save && GetNextDlgTabItem(page, allow, FALSE) == save);
    CHECK(SendMessageW(save, BM_GETCHECK, 0, 0) == BST_UNCHECKED);
    click(save);
    CHECK(SendMessageW(save, BM_GETCHECK, 0, 0) == BST_CHECKED);
    CHECK(read_config().find(R"("allow_save":true)") != std::string::npos);
    {
        SetFocus(save);
        MSG down{save, WM_KEYDOWN, VK_SPACE, 1, 0, {}};
        MSG up{save, WM_KEYUP, VK_SPACE, static_cast<LPARAM>(0xC0000001), 0, {}};
        IsDialogMessageW(bar, &down);
        IsDialogMessageW(bar, &up);
        PumpFor(300ms);
    }
    CHECK(SendMessageW(save, BM_GETCHECK, 0, 0) == BST_UNCHECKED);
    config = read_config();
    CHECK(config.find(R"("allow_save":false)") != std::string::npos && config.find("9.9") != std::string::npos);
    config.replace(config.find(R"("allow_save":false)"), 18, R"("allow_save":true)");  // 别的 IDE 改了
    std::ofstream(data / "config.json") << config;
    ShowWindow(page, SW_HIDE);
    ShowWindow(page, SW_SHOW);
    PumpFor(300ms);
    CHECK(SendMessageW(save, BM_GETCHECK, 0, 0) == BST_CHECKED);

    library.notify(NL_UNLOAD_FROM_IDE, 0, 0);
    CHECK(PluginThreadsAtMost(0));
    DestroyWindow(bar);
    ShowWindow(g_frame, SW_HIDE);
    CHECK(FreeLibrary(library.module) && GetModuleHandleW(L"ELinker.fne") == nullptr);
}

void TestConfig(const wchar_t* path, const fs::path& data) {
    const auto port_with = [&](const char* config) {
        std::ofstream(data / "config.json") << config;
        Library library(path);
        library.notify(NL_IDE_READY, 0, 0);
        const int port = FindPort();
        library.notify(NL_UNLOAD_FROM_IDE, 0, 0);
        FreeLibrary(library.module);
        return port;
    };
    CHECK(port_with(R"({"allow_connections": false})") == 0);
    CHECK(port_with(R"({"allow_connections": true})") != 0);
    CHECK(port_with("not json") != 0);

    CHECK(fs::file_size(data / "logs" / "ELinker.log") > 0);
    fs::resize_file(data / "logs" / "ELinker.log", 1024 * 1024 + 1);
    CHECK(port_with("{}") != 0);
    CHECK(fs::file_size(data / "logs" / "ELinker.log") < 10000 && fs::exists(data / "logs" / "ELinker.old.log"));
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc != 2) {
        std::puts("usage: plugin_test <ELinker.fne>");
        return 2;
    }
    const TestData data;
    const WinsockScope winsock;
    const fs::path project = data.path / L"测试 - [1].e";
    std::ofstream(project) << "x";

    BlockOutside();
    CreateIdeWindows(L"易语言 - " + project.wstring() + L" [无编译条件] - Windows窗口程序 - [程序集: 测试]");
    const std::u8string utf8 = project.u8string();
    TestLifecycle(argv[1], std::string(utf8.begin(), utf8.end()));
    TestWorkBar(argv[1]);
    TestQuietTrees(argv[1]);
    TestNeighborTab(argv[1]);
    TestDialogManager(argv[1]);
    TestNothingLeft(argv[1], data.path / "ELinker", false);
    TestNothingLeft(argv[1], data.path / "ELinker", true);
    TestAbout(argv[1], data.path / "ELinker");
    TestConfig(argv[1], data.path / "ELinker");
    return Failures();
}
