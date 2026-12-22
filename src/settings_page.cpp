#include "settings_page.h"

#include <commctrl.h>
#include <shellapi.h>

#include <algorithm>
#include <utility>

#include "ide.h"
#include "ide_info.h"
#include "module.h"
#include "text.h"
#include "version.h"

namespace {

constexpr wchar_t kWindowClass[] = L"ELinkerSettingsPage";
constexpr const wchar_t* kMenu[] = {L"状态", L"接入", L"关于"};
constexpr UINT_PTR kSubclassId = 1;

enum Message : UINT {
    kRefresh = WM_APP,  // 服务状态变了，或者后台取到了工程路径和版本
    kProjectChanged,    // IDE 主窗口标题变了
};

// 设计图按 12 像素高的宋体画，其他字号按比例放大。
constexpr int kDesignLineHeight = 12;
constexpr int kMargin = 8;
constexpr int kRowHeight = 18;
constexpr int kButtonHeight = 23;

constexpr COLORREF kRunningColor = RGB(0, 128, 0);

std::wstring Url(int port) {
    return L"http://127.0.0.1:" + std::to_wstring(port) + L"/mcp";
}

HMENU ControlId(int id) {
    return reinterpret_cast<HMENU>(static_cast<INT_PTR>(id));
}

}  // namespace

SettingsPage::SettingsPage(HWND parent, HWND ide_window, McpService& service, Background& background)
    : ide_window_(ide_window), service_(service), background_(background), config_(LoadConfig()) {
    const INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_LISTVIEW_CLASSES | ICC_TAB_CLASSES};
    InitCommonControlsEx(&controls);

    WNDCLASSW window_class{};
    window_class.lpfnWndProc = PageProc;
    window_class.hInstance = ThisModule();
    window_class.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
    window_class.hbrBackground = GetSysColorBrush(COLOR_BTNFACE);
    window_class.lpszClassName = kWindowClass;
    RegisterClassW(&window_class);
    // 不能加 WS_EX_CONTROLPARENT，原因见 ControlProc。
    window_ = CreateWindowExW(0, kWindowClass, nullptr, WS_CHILD | WS_CLIPCHILDREN | WS_CLIPSIBLINGS, 0, 0, 0, 0, parent,
                              nullptr, window_class.hInstance, this);

    font_ = reinterpret_cast<HFONT>(SendMessageW(parent, WM_GETFONT, 0, 0));
    const HDC dc = GetDC(window_);
    const HGDIOBJ old = SelectObject(dc, font_);
    TEXTMETRICW metrics;
    GetTextMetricsW(dc, &metrics);
    SelectObject(dc, old);
    ReleaseDC(window_, dc);
    line_height_ = metrics.tmHeight;
    label_width_ = TextWidth(L"当前工程") + Scale(8);

    menu_ = Add(kSectionCount, WC_LISTBOXW, nullptr,
                WS_TABSTOP | WS_VISIBLE | LBS_NOTIFY | LBS_OWNERDRAWFIXED | LBS_HASSTRINGS | LBS_NOINTEGRALHEIGHT,
                WS_EX_CLIENTEDGE);
    SendMessageW(menu_, LB_SETITEMHEIGHT, 0, Scale(kRowHeight));
    for (const wchar_t* item : kMenu) {
        SendMessageW(menu_, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(item));
    }
    CreateStatus();
    CreateAccess();
    CreateAbout();
    Select(kStatus);

    service_.Observe(window_, kRefresh);
}

SettingsPage::~SettingsPage() {
    service_.Observe(nullptr, 0);
    background_.Wait();  // 后台工作可能还要向窗口投递消息
    if (window_) {
        DestroyWindow(window_);
    }
    UnregisterClassW(kWindowClass, ThisModule());
}

void SettingsPage::Open() {
    Select(kStatus);
    SetFocus(menu_);
}

// ---------------------------------------------------------------- 创建控件

HWND SettingsPage::Add(Section section, const wchar_t* class_name, const wchar_t* text, DWORD style, DWORD ex_style) {
    static int next_id = 100;
    const HWND control = CreateWindowExW(ex_style, class_name, text, WS_CHILD | style, 0, 0, 0, 0, window_,
                                         ControlId(next_id++), ThisModule(), nullptr);
    SendMessageW(control, WM_SETFONT, reinterpret_cast<WPARAM>(font_), FALSE);
    if (style & WS_TABSTOP) {
        SetWindowSubclass(control, ControlProc, kSubclassId, 0);
    }
    if (section != kSectionCount) {
        controls_[section].push_back(control);
    }
    return control;
}

// SS_EDITCONTROL 让长的地址、文件名在任意位置换行，窄的时候不会被截掉。
HWND SettingsPage::AddText(Section section, const wchar_t* text, DWORD style) {
    return Add(section, WC_STATICW, text, SS_NOPREFIX | (style ? style : SS_LEFT | SS_EDITCONTROL));
}

void SettingsPage::CreateStatus() {
    service_label_ = AddText(kStatus, L"服务");
    service_text_ = AddText(kStatus, L"");
    address_label_ = AddText(kStatus, L"地址");
    address_text_ = AddText(kStatus, L"");
    port_note_ = AddText(kStatus, L"");
    version_label_ = AddText(kStatus, L"IDE 版本");
    version_text_ = AddText(kStatus, L"");
    project_label_ = AddText(kStatus, L"当前工程");
    project_text_ = AddText(kStatus, L"", SS_LEFTNOWORDWRAP | SS_PATHELLIPSIS | SS_NOTIFY);
    client_label_ = AddText(kStatus, L"最近连接");
    client_text_ = AddText(kStatus, L"");
    line_ = Add(kStatus, WC_STATICW, nullptr, SS_ETCHEDHORZ);
    allow_ = Add(kStatus, WC_BUTTONW, L"允许 AI 工具连接", WS_TABSTOP | BS_AUTOCHECKBOX | BS_MULTILINE | BS_TOP);
    SendMessageW(allow_, BM_SETCHECK, config_.allow_connections ? BST_CHECKED : BST_UNCHECKED, 0);

    // 鼠标停留在工程路径上时显示完整路径。
    tooltip_ = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr, WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX, 0, 0, 0,
                               0, window_, nullptr, ThisModule(), nullptr);
    wchar_t empty[] = L"";
    TOOLINFOW tool{TTTOOLINFOW_V1_SIZE, TTF_IDISHWND | TTF_SUBCLASS, window_, reinterpret_cast<UINT_PTR>(project_text_)};
    tool.lpszText = empty;
    SendMessageW(tooltip_, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&tool));
    SendMessageW(tooltip_, TTM_SETMAXTIPWIDTH, 0, Scale(500));
}

void SettingsPage::CreateAccess() {
    tool_label_ = AddText(kAccess, L"AI 工具");
    tool_ = Add(kAccess, WC_COMBOBOXW, nullptr, WS_TABSTOP | WS_VSCROLL | CBS_DROPDOWNLIST);
    for (const wchar_t* name : {L"Claude Code", L"Codex", L"通用 JSON"}) {
        SendMessageW(tool_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(name));
    }
    SendMessageW(tool_, CB_SETCURSEL, 0, 0);
    hint_ = AddText(kAccess, L"");
    command_ = Add(kAccess, WC_EDITW, nullptr, WS_TABSTOP | ES_MULTILINE | ES_READONLY, WS_EX_CLIENTEDGE);
    copy_ = Add(kAccess, WC_BUTTONW, L"复制", WS_TABSTOP | BS_PUSHBUTTON);
    copied_ = AddText(kAccess, L"");
}

void SettingsPage::CreateAbout() {
    version_ = AddText(kAbout, (L"ELinker " + FromUtf8(kVersion)).c_str());
    components_label_ = AddText(kAbout, L"使用的开源组件：");
    components_ = Add(kAbout, WC_LISTVIEWW, nullptr,
                      WS_TABSTOP | LVS_REPORT | LVS_SINGLESEL | LVS_NOSORTHEADER, WS_EX_CLIENTEDGE);
    const auto add_column = [&](int index, const wchar_t* text) {
        LVCOLUMNW column{};
        column.mask = LVCF_TEXT;
        column.pszText = const_cast<wchar_t*>(text);
        SendMessageW(components_, LVM_INSERTCOLUMNW, static_cast<WPARAM>(index), reinterpret_cast<LPARAM>(&column));
    };
    add_column(0, L"组件");
    add_column(1, L"许可证");
    const auto add_component = [&](const wchar_t* name, const wchar_t* license) {
        LVITEMW item{};
        item.mask = LVIF_TEXT;
        item.iItem = ListView_GetItemCount(components_);
        item.pszText = const_cast<wchar_t*>(name);
        SendMessageW(components_, LVM_INSERTITEMW, 0, reinterpret_cast<LPARAM>(&item));
        item.iSubItem = 1;
        item.pszText = const_cast<wchar_t*>(license);
        SendMessageW(components_, LVM_SETITEMTEXTW, static_cast<WPARAM>(item.iItem), reinterpret_cast<LPARAM>(&item));
    };
    add_component(L"nlohmann/json", L"MIT");
    add_component(L"CivetWeb", L"MIT");
    add_component(L"Microsoft Detours", L"MIT");
    open_logs_ = Add(kAbout, WC_BUTTONW, L"打开日志文件夹", WS_TABSTOP | BS_PUSHBUTTON);
}

// ---------------------------------------------------------------- 布局

int SettingsPage::Scale(int pixels) const {
    return MulDiv(pixels, line_height_, kDesignLineHeight);
}

int SettingsPage::TextWidth(const wchar_t* text) const {
    const HDC dc = GetDC(window_);
    const HGDIOBJ old = SelectObject(dc, font_);
    SIZE size;
    GetTextExtentPoint32W(dc, text, lstrlenW(text), &size);
    SelectObject(dc, old);
    ReleaseDC(window_, dc);
    return size.cx;
}

// 按宽度换行并放好一段文字，返回它的高度。
int SettingsPage::PlaceText(HWND control, int x, int y, int width) const {
    const std::wstring text = ide::WindowTitle(control);
    RECT rect{0, 0, width, 0};
    if (GetWindowLongW(control, GWL_STYLE) & SS_EDITCONTROL) {
        const HDC dc = GetDC(control);
        const HGDIOBJ old = SelectObject(dc, font_);
        DrawTextW(dc, text.c_str(), -1, &rect, DT_CALCRECT | DT_NOPREFIX | DT_WORDBREAK | DT_EDITCONTROL);
        SelectObject(dc, old);
        ReleaseDC(control, dc);
    }
    const int height = std::max<int>(rect.bottom, line_height_);
    MoveWindow(control, x, y, width, height, TRUE);
    return height;
}

// 放一行“名称 + 内容”，返回下一行的位置。
int SettingsPage::PlaceRow(HWND label, HWND value, int y) const {
    const int padding = Scale(kRowHeight) - line_height_;
    if (label) {
        PlaceText(label, Scale(kMargin), y + padding / 2, label_width_);
    }
    const int x = Scale(kMargin) + label_width_;
    return y + PlaceText(value, x, y + padding / 2, width_ - x - Scale(kMargin)) + padding;
}

void SettingsPage::Layout() {
    RECT rect;
    GetClientRect(window_, &rect);
    width_ = std::max<int>(rect.right, label_width_ * 2);
    const int margin = Scale(kMargin);
    const int menu_height = Scale(kRowHeight) * kSectionCount + 2 * GetSystemMetrics(SM_CYEDGE);
    MoveWindow(menu_, margin, margin, width_ - 2 * margin, menu_height, TRUE);
    const int y = margin + menu_height + Scale(10);
    switch (section_) {
        case kStatus: LayoutStatus(y); break;
        case kAccess: LayoutAccess(y); break;
        case kAbout: LayoutAbout(y); break;
        default: break;
    }
}

void SettingsPage::LayoutStatus(int y) {
    y = PlaceRow(service_label_, service_text_, y);
    y = PlaceRow(address_label_, address_text_, y);
    if (GetWindowTextLengthW(port_note_) > 0) {
        y = PlaceRow(nullptr, port_note_, y);
    }
    y = PlaceRow(version_label_, version_text_, y);
    y = PlaceRow(project_label_, project_text_, y);
    y = PlaceRow(client_label_, client_text_, y);

    const int margin = Scale(kMargin);
    y += margin;
    MoveWindow(line_, margin, y, width_ - 2 * margin, 2, TRUE);
    y += 2 + margin;
    // 复选框的方框占去一截宽度，放不下时文字换成两行。
    const int text_width = width_ - 2 * margin - GetSystemMetrics(SM_CXMENUCHECK) - Scale(5);
    const int lines = TextWidth(L"允许 AI 工具连接") > text_width ? 2 : 1;
    const int height = lines * line_height_ + Scale(kRowHeight) - line_height_;
    MoveWindow(allow_, margin, y, width_ - 2 * margin, height, TRUE);
}

void SettingsPage::LayoutAccess(int y) {
    const int margin = Scale(kMargin);
    const int full_width = width_ - 2 * margin;
    const int x = margin + label_width_;
    MoveWindow(tool_, x, y, width_ - x - margin, Scale(120), TRUE);  // 高度包括展开的列表
    RECT box;
    GetWindowRect(tool_, &box);
    const int box_height = box.bottom - box.top;
    PlaceText(tool_label_, margin, y + (box_height - line_height_) / 2, label_width_);
    y += box_height + Scale(13);
    y += PlaceText(hint_, margin, y, full_width) + Scale(3);

    const int button_height = Scale(kButtonHeight);
    MoveWindow(command_, margin, y, full_width, 9 * line_height_ + Scale(kMargin), TRUE);
    y += 9 * line_height_ + 2 * margin;
    const int button_width = std::max(Scale(75), TextWidth(L"复制") + Scale(24));
    MoveWindow(copy_, margin, y, button_width, button_height, TRUE);
    PlaceText(copied_, margin + button_width + margin, y + (button_height - line_height_) / 2, TextWidth(L"已复制"));
}

void SettingsPage::LayoutAbout(int y) {
    const int margin = Scale(kMargin);
    const int full_width = width_ - 2 * margin;
    y += Scale(3);
    y += PlaceText(version_, margin, y, full_width) + Scale(16);
    y += PlaceText(components_label_, margin, y, full_width) + Scale(3);
    MoveWindow(components_, margin, y, full_width, Scale(88), TRUE);
    RECT list;
    GetClientRect(components_, &list);
    const int license_width = Scale(62);
    ListView_SetColumnWidth(components_, 0, list.right - license_width);
    ListView_SetColumnWidth(components_, 1, license_width);
    y += Scale(88) + margin;
    const int button_width = std::min(TextWidth(L"打开日志文件夹") + Scale(24), full_width);
    MoveWindow(open_logs_, margin, y, button_width, Scale(kButtonHeight), TRUE);
}

// ---------------------------------------------------------------- 内容

void SettingsPage::Select(Section section) {
    section_ = section;
    SendMessageW(menu_, LB_SETCURSEL, section, 0);
    for (int i = 0; i < kSectionCount; ++i) {
        for (const HWND control : controls_[i]) {
            ShowWindow(control, i == section ? SW_SHOWNA : SW_HIDE);
        }
    }
    Refresh();
}

// 更新当前这一项的内容。看不见时只记下来，等下次显示出来再更新。
void SettingsPage::Refresh() {
    if (!IsWindowVisible(window_)) {
        stale_ = true;
        return;
    }
    stale_ = false;
    if (section_ == kStatus) {
        RefreshStatus();
    } else if (section_ == kAccess) {
        RefreshAccess();
    }
    Layout();
}

void SettingsPage::SetText(HWND control, const std::wstring& text) const {
    if (ide::WindowTitle(control) != text) {
        SetWindowTextW(control, text.c_str());
    }
}

void SettingsPage::RefreshStatus() {
    using State = ServiceStatus::State;
    const ServiceStatus status = service_.Status();
    const bool running = status.state == State::kRunning;
    switch (status.state) {
        case State::kRunning: SetText(service_text_, L"运行中"); break;
        case State::kStarting: SetText(service_text_, L"正在启动"); break;
        case State::kStopped: SetText(service_text_, L"已停止，连接已断开"); break;
        case State::kNoPort: SetText(service_text_, L"未启动，端口都被占用"); break;
    }
    SetText(address_text_, running ? Url(status.port) : L"无");
    SetText(port_note_, running && status.port != McpService::kFirstPort
                            ? std::to_wstring(McpService::kFirstPort) + L" 被占用，改用 " + std::to_wstring(status.port)
                            : L"");

    std::wstring client = L"无";
    if (!status.client.empty()) {
        wchar_t time[16];
        swprintf_s(time, L"  %02d:%02d", status.client_time.wHour, status.client_time.wMinute);
        client = FromUtf8(status.client) + time;
    }
    SetText(client_text_, client);

    const std::lock_guard lock(facts_->mutex);
    SetText(version_text_, facts_->ide_version);
    std::wstring project = facts_->project.empty() ? L"无" : facts_->project;
    SetText(project_text_, project);
    TOOLINFOW tool{TTTOOLINFOW_V1_SIZE, TTF_IDISHWND | TTF_SUBCLASS, window_, reinterpret_cast<UINT_PTR>(project_text_)};
    tool.lpszText = facts_->project.data();
    SendMessageW(tooltip_, TTM_UPDATETIPTEXTW, 0, reinterpret_cast<LPARAM>(&tool));
}

void SettingsPage::RefreshAccess() {
    const ServiceStatus status = service_.Status();
    const int port = status.port != 0 ? status.port : McpService::kFirstPort;
    // 端口不同名字也不同，这样几个 IDE 可以同时配置。
    const std::wstring name = port == McpService::kFirstPort ? L"elinker" : L"elinker-" + std::to_wstring(port);

    const LRESULT tool = SendMessageW(tool_, CB_GETCURSEL, 0, 0);
    SetText(hint_, tool == 2 ? L"加到 AI 工具的 MCP 配置里：" : L"在终端执行一次：");
    std::wstring command;
    if (tool == 0) {
        command = L"claude mcp add --transport http " + name + L" " + Url(port);
    } else if (tool == 1) {
        command = L"codex mcp add " + name + L" --url " + Url(port);
    } else {
        command = L"{\r\n \"mcpServers\": {\r\n  \"" + name + L"\": {\r\n   \"type\": \"http\",\r\n   \"url\": \"" +
                  Url(port) + L"\"\r\n  }\r\n }\r\n}";
    }
    if (ide::WindowTitle(command_) != command) {
        SetWindowTextW(command_, command.c_str());
        SetText(copied_, L"");
    }
}

// 工程路径和版本要读磁盘，放到后台取，取到后再更新一次。
void SettingsPage::RequestFacts() {
    background_.Post([facts = facts_, window = window_, title = ide::WindowTitle(ide_window_)] {
        const std::wstring project = ProjectPath(title).value_or(L"");
        const wchar_t* version = IdeSupported() ? L"5.95（已支持）" : L"未核对过的版本";
        {
            const std::lock_guard lock(facts->mutex);
            facts->project = project;
            facts->ide_version = version;
        }
        PostMessageW(window, kRefresh, 0, 0);
    });
}

// ---------------------------------------------------------------- 消息

void SettingsPage::OnShow(bool shown) {
    if (shown) {
        // 标题变化说明打开、关闭或另存了工程。只在页面打开期间关心。
        SetWindowSubclass(ide_window_, IdeWindowProc, kSubclassId, reinterpret_cast<DWORD_PTR>(window_));
        RequestFacts();
        PostMessageW(window_, kRefresh, 0, 0);  // 这时窗口还没有真正显示
    } else {
        RemoveWindowSubclass(ide_window_, IdeWindowProc, kSubclassId);
    }
}

void SettingsPage::OnToggleAllow() {
    config_.allow_connections = SendMessageW(allow_, BM_GETCHECK, 0, 0) == BST_CHECKED;
    if (config_.allow_connections) {
        service_.Start();
    } else {
        service_.Stop();
    }
    background_.Post([config = config_] { SaveConfig(config); });
}

void SettingsPage::OnCopy() {
    const std::wstring text = ide::WindowTitle(command_);
    const size_t size = (text.size() + 1) * sizeof(wchar_t);
    SetText(copied_, L"");
    const HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, size);
    if (!memory || !OpenClipboard(window_)) {
        GlobalFree(memory);
        return;
    }
    memcpy(GlobalLock(memory), text.c_str(), size);
    GlobalUnlock(memory);
    EmptyClipboard();
    if (SetClipboardData(CF_UNICODETEXT, memory)) {
        SetText(copied_, L"已复制");
    } else {
        GlobalFree(memory);
    }
    CloseClipboard();
}

void SettingsPage::OnOpenLogs() {
    background_.Post([] {
        const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        ShellExecuteW(nullptr, L"open", LogFolder().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        if (SUCCEEDED(com)) {
            CoUninitialize();
        }
    });
}

void SettingsPage::DrawMenuItem(const DRAWITEMSTRUCT& item) const {
    const bool selected = item.itemState & ODS_SELECTED;
    RECT rect = item.rcItem;
    FillRect(item.hDC, &rect, GetSysColorBrush(selected ? COLOR_HIGHLIGHT : COLOR_WINDOW));
    if (item.itemID < kSectionCount) {
        SetBkMode(item.hDC, TRANSPARENT);
        SetTextColor(item.hDC, GetSysColor(selected ? COLOR_HIGHLIGHTTEXT : COLOR_WINDOWTEXT));
        rect.left += Scale(5);
        DrawTextW(item.hDC, kMenu[item.itemID], -1, &rect, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
    }
    if ((item.itemState & ODS_FOCUS) && !(item.itemState & ODS_NOFOCUSRECT)) {
        SetTextColor(item.hDC, GetSysColor(COLOR_WINDOWTEXT));
        DrawFocusRect(item.hDC, &item.rcItem);
    }
}

LRESULT SettingsPage::OnColor(HDC dc, HWND control) const {
    COLORREF color = GetSysColor(COLOR_BTNTEXT);
    if (control == service_text_ && service_.Status().state == ServiceStatus::State::kRunning) {
        color = kRunningColor;
    } else if (control == port_note_) {
        color = GetSysColor(COLOR_GRAYTEXT);
    }
    SetTextColor(dc, color);
    SetBkColor(dc, GetSysColor(COLOR_BTNFACE));
    return reinterpret_cast<LRESULT>(GetSysColorBrush(COLOR_BTNFACE));
}

LRESULT SettingsPage::OnMessage(UINT message, WPARAM wparam, LPARAM lparam) {
    const HWND control = reinterpret_cast<HWND>(lparam);
    switch (message) {
        case WM_SIZE:
            Layout();
            return 0;
        case WM_SHOWWINDOW:
            OnShow(wparam != FALSE);
            break;
        case WM_PAINT:
            // 工作夹整体隐藏再显示时，我们收不到别的通知。
            if (stale_) {
                PostMessageW(window_, kProjectChanged, 0, 0);
            }
            break;
        case WM_SETFOCUS:
            SetFocus(menu_);
            return 0;
        case kProjectChanged:
            if (IsWindowVisible(window_)) {
                RequestFacts();
            }
            Refresh();
            return 0;
        case kRefresh:
            Refresh();
            return 0;
        case WM_CTLCOLORSTATIC:
        case WM_CTLCOLORBTN:
            return OnColor(reinterpret_cast<HDC>(wparam), control);
        case WM_DRAWITEM:
            DrawMenuItem(*reinterpret_cast<const DRAWITEMSTRUCT*>(lparam));
            return TRUE;
        case WM_COMMAND:
            if (control == menu_ && HIWORD(wparam) == LBN_SELCHANGE) {
                Select(static_cast<Section>(SendMessageW(menu_, LB_GETCURSEL, 0, 0)));
            } else if (control == allow_) {
                OnToggleAllow();
            } else if (control == tool_ && HIWORD(wparam) == CBN_SELCHANGE) {
                Refresh();
            } else if (control == copy_) {
                OnCopy();
            } else if (control == open_logs_) {
                OnOpenLogs();
            }
            return 0;
        case WM_NCDESTROY:
            // 可能是我们自己销毁，也可能是 IDE 退出时随工作夹一起销毁。
            RemoveWindowSubclass(ide_window_, IdeWindowProc, kSubclassId);
            SetWindowLongPtrW(window_, GWLP_USERDATA, 0);
            return DefWindowProcW(std::exchange(window_, nullptr), message, wparam, lparam);
    }
    return DefWindowProcW(window_, message, wparam, lparam);
}

LRESULT CALLBACK SettingsPage::PageProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    if (message == WM_NCCREATE) {
        auto* const page = static_cast<SettingsPage*>(reinterpret_cast<const CREATESTRUCTW*>(lparam)->lpCreateParams);
        page->window_ = window;
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(page));
    }
    auto* const page = reinterpret_cast<SettingsPage*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    return page ? page->OnMessage(message, wparam, lparam) : DefWindowProcW(window, message, wparam, lparam);
}

// 让页面里的控件完全不参与系统的对话框管理器，键盘操作自己处理。
//
// 工作夹是 MFC 对话框，发给它里面任何控件的键盘和鼠标消息都会先经过 IsDialogMessage。
// 点击的旧焦点或新焦点是普通按钮时，它从按钮开始逐个查找默认按钮，回到起点才停，没有次数上限：
// - 起点由下往上找，遇到第一个带 WS_EX_CONTROLPARENT 的父窗口就停；
// - 前进时却只进入带这个样式的窗口，而我们的上一层（IDE 的页签控件）没有。
// 所以页面带这个样式时，起点是按钮自己，却永远走不回来，IDE 就此卡死。
// 不带时，起点是页签控件，它就在对话框的第一层，任何查找都能走完一圈。
//
// 另外，不承认自己是普通按钮，它就不会把按钮改成“默认按钮”的样子；普通按键都留给自己，
// 它就不会把回车变成 WM_COMMAND 发给 IDE 的对话框。Alt 组合键不拦，和 IDE 自己的控件一样。
LRESULT CALLBACK SettingsPage::ControlProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam, UINT_PTR, DWORD_PTR) {
    constexpr LRESULT kPushButton = DLGC_DEFPUSHBUTTON | DLGC_UNDEFPUSHBUTTON;
    const HWND page = GetParent(window);
    switch (message) {
        case WM_GETDLGCODE: {
            const auto* key = reinterpret_cast<const MSG*>(lparam);
            const LRESULT code = DefSubclassProc(window, message, wparam, lparam) & ~kPushButton;
            return key && (key->message == WM_KEYDOWN || key->message == WM_CHAR) ? code | DLGC_WANTALLKEYS : code;
        }
        case WM_KEYDOWN:
            if (wparam == VK_TAB) {
                // 开始用键盘操作了，显示焦点框。
                SendMessageW(page, WM_CHANGEUISTATE, MAKEWPARAM(UIS_CLEAR, UISF_HIDEFOCUS), 0);
                SetFocus(GetNextDlgTabItem(page, window, GetKeyState(VK_SHIFT) < 0));
                return 0;
            }
            if (wparam == VK_RETURN && (DefSubclassProc(window, WM_GETDLGCODE, 0, 0) & kPushButton)) {
                if (!(HIWORD(lparam) & KF_REPEAT)) {
                    SendMessageW(page, WM_COMMAND, MAKEWPARAM(GetDlgCtrlID(window), BN_CLICKED),
                                 reinterpret_cast<LPARAM>(window));
                }
                return 0;
            }
            break;
        case WM_CHAR:
            if (wparam == VK_TAB || wparam == VK_RETURN) {
                return 0;  // 上面已经处理过，再交给控件只会响一声
            }
            break;
    }
    return DefSubclassProc(window, message, wparam, lparam);
}

LRESULT CALLBACK SettingsPage::IdeWindowProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam, UINT_PTR,
                                             DWORD_PTR page) {
    const LRESULT result = DefSubclassProc(window, message, wparam, lparam);
    if (message == WM_SETTEXT) {
        PostMessageW(reinterpret_cast<HWND>(page), kProjectChanged, 0, 0);
    }
    return result;
}
