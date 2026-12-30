#include "settings_page.h"

#include <commctrl.h>
#include <shellapi.h>

#include <algorithm>
#include <utility>

#include "ide.h"
#include "ide/ide_version.h"
#include "ide/project.h"
#include "ide_info.h"
#include "instances.h"
#include "module.h"
#include "text.h"
#include "version.h"

namespace {

constexpr wchar_t kWindowClass[] = L"ELinkerSettingsPage";
constexpr const wchar_t* kMenu[] = {L"状态", L"接入", L"关于"};
constexpr wchar_t kAboutNewVersion[] = L"关于（有新版本）";
constexpr wchar_t kHomeText[] = L"github.com/sxhoio/ELinker";
constexpr wchar_t kHomeUrl[] = L"https://github.com/sxhoio/ELinker";
constexpr wchar_t kReleasesUrl[] = L"https://github.com/sxhoio/ELinker/releases/latest";
constexpr UINT_PTR kSubclassId = 1;
constexpr DWORD_PTR kLinkControl = 1;  // ControlProc 的附加参数：这个控件是链接

// PlaceText 按这个样式判断要不要换行，链接是按钮，也用同一个判断。
static_assert(BS_MULTILINE == SS_EDITCONTROL);

enum Message : UINT {
    kRefresh = WM_APP,  // 服务状态变了，或者后台取到了工程路径和版本
    kProjectChanged,    // IDE 主窗口标题变了
    kThemeCheck,        // eide 的配色可能变了；wParam 非零时直接重读，否则先看配置文件改没改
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

// 地址下面的一行：这个 IDE 自己的地址。用不了共用端口时，说明原因和改用的端口。
std::wstring PortNote(const ServiceStatus& status) {
    using shared_port::Problem;
    const std::wstring shared = std::to_wstring(instances::SharedPort());
    const std::wstring instead = L"，改用 " + std::to_wstring(status.port);
    switch (status.problem) {
        case Problem::kOccupied: return shared + L" 被旧版 ELinker 或别的程序占用" + instead;
        case Problem::kJoining: return L"正在加入 " + shared + L"，先用 " + std::to_wstring(status.port);
        case Problem::kRefused: return L"没能和其他易语言共用 " + shared + instead;
        default: return L"只连这个 IDE：" + Url(status.own_port);
    }
}

HMENU ControlId(int id) {
    return reinterpret_cast<HMENU>(static_cast<INT_PTR>(id));
}

}  // namespace

SettingsPage::SettingsPage(HWND parent, HWND ide_window, McpService& service, Background& background, Updater& updater)
    : ide_window_(ide_window), service_(service), background_(background), updater_(updater), config_(LoadConfig()) {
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
    LOGFONTW link_font{};
    GetObjectW(font_, sizeof(link_font), &link_font);
    link_font.lfUnderline = TRUE;
    link_font_ = CreateFontIndirectW(&link_font);
    label_width_ = TextWidth(L"当前工程") + Scale(8);

    menu_ = Add(kSectionCount, WC_LISTBOXW, nullptr,
                WS_TABSTOP | WS_VISIBLE | LBS_NOTIFY | LBS_OWNERDRAWFIXED | LBS_HASSTRINGS | LBS_NOINTEGRALHEIGHT,
                WS_EX_CLIENTEDGE);
    SendMessageW(menu_, LB_SETITEMHEIGHT, 0, Scale(kRowHeight));
    for (const wchar_t* item : kMenu) {
        SendMessageW(menu_, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(item));
    }
    theme_.Add(menu_, Theme::kMenu);
    CreateStatus();
    CreateAccess();
    CreateAbout();
    Select(kStatus);

    service_.Observe(window_, kRefresh);
    updater_.Observe(window_, kRefresh);
}

SettingsPage::~SettingsPage() {
    service_.Observe(nullptr, 0);
    updater_.Observe(nullptr, 0);
    background_.Wait();  // 后台工作可能还要向窗口投递消息
    if (window_) {
        DestroyWindow(window_);
    }
    UnregisterClassW(kWindowClass, ThisModule());
    DeleteObject(link_font_);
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

// 自绘按钮，外观是链接。点击、焦点和空格键由按钮自己处理。
HWND SettingsPage::AddLink(Section section, const wchar_t* text) {
    const HWND link = Add(section, WC_BUTTONW, text, WS_TABSTOP | BS_OWNERDRAW | BS_MULTILINE);
    SetWindowSubclass(link, ControlProc, kSubclassId, kLinkControl);
    return link;
}

void SettingsPage::CreateStatus() {
    service_label_ = AddText(kStatus, L"服务");
    service_text_ = AddText(kStatus, L"");
    address_label_ = AddText(kStatus, L"地址");
    address_text_ = AddText(kStatus, L"");
    port_note_ = AddText(kStatus, L"");
    version_label_ = AddText(kStatus, L"IDE 版本");
    version_text_ = AddText(kStatus, L"");
    copy_problem_ = AddLink(kStatus, L"复制这段话");
    project_label_ = AddText(kStatus, L"当前工程");
    project_text_ = AddText(kStatus, L"", SS_LEFTNOWORDWRAP | SS_PATHELLIPSIS | SS_NOTIFY);
    client_label_ = AddText(kStatus, L"最近连接");
    client_text_ = AddText(kStatus, L"");
    line_ = Add(kStatus, WC_STATICW, nullptr, SS_ETCHEDHORZ);
    allow_ = Add(kStatus, WC_BUTTONW, L"允许 AI 工具连接", WS_TABSTOP | BS_AUTOCHECKBOX | BS_MULTILINE | BS_TOP);
    SendMessageW(allow_, BM_SETCHECK, config_.allow_connections ? BST_CHECKED : BST_UNCHECKED, 0);
    allow_save_ = Add(kStatus, WC_BUTTONW, L"允许 AI 保存工程", WS_TABSTOP | BS_AUTOCHECKBOX | BS_MULTILINE | BS_TOP);
    SendMessageW(allow_save_, BM_SETCHECK, config_.allow_save ? BST_CHECKED : BST_UNCHECKED, 0);
    facts_->allow_save = config_.allow_save;
    allow_run_ = Add(kStatus, WC_BUTTONW, L"允许 AI 运行工程", WS_TABSTOP | BS_AUTOCHECKBOX | BS_MULTILINE | BS_TOP);
    SendMessageW(allow_run_, BM_SETCHECK, config_.allow_run ? BST_CHECKED : BST_UNCHECKED, 0);
    facts_->allow_run = config_.allow_run;
    theme_.Add(line_, Theme::kLine);
    theme_.Add(allow_, Theme::kCheckBox);
    theme_.Add(allow_save_, Theme::kCheckBox);
    theme_.Add(allow_run_, Theme::kCheckBox);

    // 鼠标停留在工程路径上时显示完整路径。
    tooltip_ = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr, WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX, 0, 0, 0,
                               0, window_, nullptr, ThisModule(), nullptr);
    wchar_t empty[] = L"";
    TOOLINFOW tool{TTTOOLINFOW_V1_SIZE, TTF_IDISHWND | TTF_SUBCLASS, window_, reinterpret_cast<UINT_PTR>(project_text_)};
    tool.lpszText = empty;
    SendMessageW(tooltip_, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&tool));
    SendMessageW(tooltip_, TTM_SETMAXTIPWIDTH, 0, Scale(500));
    theme_.Add(tooltip_, Theme::kTooltip);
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
    theme_.Add(tool_, Theme::kCombo);
    theme_.Add(command_, Theme::kEdit);
    theme_.Add(copy_, Theme::kButton);
}

void SettingsPage::CreateAbout() {
    version_ = AddText(kAbout, (L"ELinker " + FromUtf8(kVersion)).c_str());
    home_label_ = AddText(kAbout, L"主页");
    home_ = AddLink(kAbout, kHomeText);
    update_label_ = AddText(kAbout, L"更新");
    update_text_ = AddText(kAbout, L"");
    releases_ = AddLink(kAbout, L"打开发布页");
    update_ = Add(kAbout, WC_BUTTONW, L"检查更新", WS_TABSTOP | BS_PUSHBUTTON);
    auto_check_ = Add(kAbout, WC_BUTTONW, L"每天自动检查更新", WS_TABSTOP | BS_AUTOCHECKBOX | BS_MULTILINE | BS_TOP);
    SendMessageW(auto_check_, BM_SETCHECK, config_.check_updates ? BST_CHECKED : BST_UNCHECKED, 0);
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
    theme_.Add(update_, Theme::kButton);
    theme_.Add(auto_check_, Theme::kCheckBox);
    theme_.Add(components_, Theme::kList);
    theme_.Add(ListView_GetHeader(components_), Theme::kHeader);
    theme_.Add(open_logs_, Theme::kButton);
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

// 位置和大小没变就不动。移动时不搬旧像素：搬过去的可能是盖在上面的别的控件。
void SettingsPage::Move(HWND control, int x, int y, int width, int height) const {
    RECT rect;
    GetWindowRect(control, &rect);
    MapWindowPoints(nullptr, window_, reinterpret_cast<POINT*>(&rect), 2);
    // 下拉框给的高度包括展开的列表，查到的只是收起时的高度，不比较。
    if (rect.left == x && rect.top == y && rect.right - rect.left == width &&
        (control == tool_ || rect.bottom - rect.top == height)) {
        return;
    }
    SetWindowPos(control, nullptr, x, y, width, height, SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOCOPYBITS);
    moved_ = true;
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
        if (IsLink(control)) {
            width = rect.right;  // 只有文字上才能点
        }
    }
    const int height = std::max<int>(rect.bottom, line_height_);
    Move(control, x, y, width, height);
    return height;
}

// 放一行“名称 + 内容”，返回下一行的位置。
int SettingsPage::PlaceRow(HWND label, HWND value, int y, int label_width) const {
    const int padding = Scale(kRowHeight) - line_height_;
    if (label) {
        PlaceText(label, Scale(kMargin), y + padding / 2, label_width);
    }
    const int x = Scale(kMargin) + label_width;
    return y + PlaceText(value, x, y + padding / 2, width_ - x - Scale(kMargin)) + padding;
}

// 放一个复选框，返回下一行的位置。
int SettingsPage::PlaceCheckBox(HWND control, int y) const {
    const int margin = Scale(kMargin);
    // 方框占去一截宽度，放不下时文字换成两行。
    const int text_width = width_ - 2 * margin - GetSystemMetrics(SM_CXMENUCHECK) - Scale(2);
    const int lines = TextWidth(ide::WindowTitle(control).c_str()) > text_width ? 2 : 1;
    const int height = lines * line_height_ + Scale(kRowHeight) - line_height_;
    Move(control, margin, y, width_ - 2 * margin, height);
    return y + height;
}

void SettingsPage::Layout() {
    RECT rect;
    GetClientRect(window_, &rect);
    width_ = std::max<int>(rect.right, label_width_ * 2);
    height_ = rect.bottom;
    const int margin = Scale(kMargin);
    const int menu_height = Scale(kRowHeight) * kSectionCount + 2 * GetSystemMetrics(SM_CYEDGE);
    Move(menu_, margin, margin, width_ - 2 * margin, menu_height);
    const int y = margin + menu_height + Scale(10);
    switch (section_) {
        case kStatus: LayoutStatus(y); break;
        case kAccess: LayoutAccess(y); break;
        case kAbout: LayoutAbout(y); break;
        default: break;
    }
    // 控件之间会互相经过对方的旧位置，有移动就整页重画一次，不留残影。
    if (std::exchange(moved_, false)) {
        RedrawWindow(window_, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);
    }
}

void SettingsPage::LayoutStatus(int y) {
    y = PlaceRow(service_label_, service_text_, y, label_width_);
    y = PlaceRow(address_label_, address_text_, y, label_width_);
    // 没有内容时藏起来，否则它会压住移上来的下一行。
    const bool noted = GetWindowTextLengthW(port_note_) > 0;
    ShowWindow(port_note_, noted ? SW_SHOWNA : SW_HIDE);
    if (noted) {
        y = PlaceRow(nullptr, port_note_, y, label_width_);
    }
    y = PlaceRow(version_label_, version_text_, y, label_width_);
    const bool disabled = [&] {
        const std::lock_guard lock(facts_->mutex);
        return !facts_->ide_problem.empty();
    }();
    ShowWindow(copy_problem_, disabled ? SW_SHOWNA : SW_HIDE);
    if (disabled) {
        y = PlaceRow(nullptr, copy_problem_, y, label_width_);
    }
    y = PlaceRow(project_label_, project_text_, y, label_width_);
    y = PlaceRow(client_label_, client_text_, y, label_width_);

    const int margin = Scale(kMargin);
    y += margin;
    Move(line_, margin, y, width_ - 2 * margin, 2);
    y = PlaceCheckBox(allow_, y + 2 + margin);
    y = PlaceCheckBox(allow_save_, y);
    PlaceCheckBox(allow_run_, y);
}

void SettingsPage::LayoutAccess(int y) {
    const int margin = Scale(kMargin);
    const int full_width = width_ - 2 * margin;
    const int x = margin + label_width_;
    Move(tool_, x, y, width_ - x - margin, Scale(120));  // 高度包括展开的列表
    RECT box;
    GetWindowRect(tool_, &box);
    const int box_height = box.bottom - box.top;
    PlaceText(tool_label_, margin, y + (box_height - line_height_) / 2, label_width_);
    y += box_height + Scale(13);
    y += PlaceText(hint_, margin, y, full_width) + Scale(3);

    const int button_height = Scale(kButtonHeight);
    Move(command_, margin, y, full_width, 9 * line_height_ + Scale(kMargin));
    y += 9 * line_height_ + 2 * margin;
    const int button_width = std::max(Scale(75), TextWidth(L"复制") + Scale(24));
    Move(copy_, margin, y, button_width, button_height);
    PlaceText(copied_, margin + button_width + margin, y + (button_height - line_height_) / 2, TextWidth(L"已复制"));
}

void SettingsPage::LayoutAbout(int y) {
    const int margin = Scale(kMargin);
    const int full_width = width_ - 2 * margin;
    const int button_height = Scale(kButtonHeight);
    const int label_width = TextWidth(L"主页") + Scale(12);
    const auto place_button = [&](HWND button) {
        const int text_width = TextWidth(ide::WindowTitle(button).c_str());
        Move(button, margin, y, std::min(std::max(Scale(75), text_width + Scale(24)), full_width), button_height);
        y += button_height;
    };
    y = PlaceRow(nullptr, version_, y, 0);
    y = PlaceRow(home_label_, home_, y, label_width);
    y = PlaceRow(update_label_, update_text_, y, label_width);
    if (GetWindowLongW(releases_, GWL_STYLE) & WS_VISIBLE) {
        y = PlaceRow(nullptr, releases_, y, label_width);
    }
    y += Scale(4);
    place_button(update_);
    y = PlaceCheckBox(auto_check_, y + Scale(6)) + Scale(13);
    y += PlaceText(components_label_, margin, y, full_width) + Scale(3);
    // 工作夹很矮时缩短列表，让下面的按钮露出来。列表自己会出滚动条。
    const int list_height = std::clamp(height_ - y - button_height - 2 * margin, Scale(40), Scale(88));
    Move(components_, margin, y, full_width, list_height);
    RECT list;
    GetClientRect(components_, &list);
    const int license_width = Scale(62);
    ListView_SetColumnWidth(components_, 0, list.right - license_width);
    ListView_SetColumnWidth(components_, 1, license_width);
    y += list_height + margin;
    place_button(open_logs_);
}

// ---------------------------------------------------------------- 内容

void SettingsPage::Select(Section section) {
    section_ = section;
    update_had_focus_ = false;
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
    } else if (section_ == kAbout) {
        RefreshAbout();
    }
    RefreshMenu();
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
    SetText(port_note_, running ? PortNote(status) : L"");

    std::wstring client = L"无";
    if (!status.client.empty()) {
        wchar_t time[16];
        swprintf_s(time, L"  %02d:%02d", status.client_time.wHour, status.client_time.wMinute);
        client = FromUtf8(status.client) + time;
    }
    SetText(client_text_, client);

    const std::lock_guard lock(facts_->mutex);
    // 停用的原因要能发回来，所以整段显示，再给一个复制的链接。
    SetText(version_text_, !facts_->checked ? L"" : facts_->ide_problem.empty() ? ide_version::Name(ide_version::Current()) + std::wstring(L"（已支持）")
                                                                                         : facts_->ide_problem);
    SendMessageW(allow_save_, BM_SETCHECK, facts_->allow_save ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageW(allow_run_, BM_SETCHECK, facts_->allow_run ? BST_CHECKED : BST_UNCHECKED, 0);
    std::wstring project = facts_->project.empty() ? L"无" : facts_->project;
    SetText(project_text_, project);
    TOOLINFOW tool{TTTOOLINFOW_V1_SIZE, TTF_IDISHWND | TTF_SUBCLASS, window_, reinterpret_cast<UINT_PTR>(project_text_)};
    tool.lpszText = facts_->project.data();
    SendMessageW(tooltip_, TTM_UPDATETIPTEXTW, 0, reinterpret_cast<LPARAM>(&tool));
}

void SettingsPage::RefreshAccess() {
    const ServiceStatus status = service_.Status();
    const int port = status.port != 0 ? status.port : instances::SharedPort();
    // 用不了共用端口时换个名字，不覆盖已经配好的。
    const std::wstring name = port == instances::SharedPort() ? L"elinker" : L"elinker-" + std::to_wstring(port);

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

void SettingsPage::RefreshAbout() {
    using State = UpdateStatus::State;
    const UpdateStatus status = updater_.Status();
    const std::wstring version = FromUtf8(status.version);
    std::wstring text;
    switch (status.state) {
        case State::kUnknown: text = L"还没有检查"; break;
        case State::kChecking: text = L"正在检查"; break;
        case State::kUpToDate: text = L"已是最新版"; break;
        case State::kAvailable: text = L"有新版本 " + version; break;
        case State::kDownloading:  // 服务器没给 Content-Length 时百分比一直是 0
            text = status.percent ? L"正在下载 " + std::to_wstring(status.percent) + L"%" : L"正在下载";
            break;
        case State::kInstalled: text = version + L" 已装好，重启易语言生效"; break;
        case State::kFailed: text = status.error; break;
    }
    SetText(update_text_, text);
    ShowWindow(releases_, status.state == State::kFailed ? SW_SHOWNA : SW_HIDE);

    const bool installed = status.state == State::kInstalled;
    SetText(update_, version.empty() || installed ? L"检查更新" : L"更新到 " + version);
    const bool enabled = !status.busy() && !installed;
    if (!enabled && GetFocus() == update_) {
        update_had_focus_ = true;
        SetFocus(menu_);  // 停在禁用的控件上，键盘就没有反应了
    }
    EnableWindow(update_, enabled);
    if (enabled && std::exchange(update_had_focus_, false) && GetFocus() == menu_) {
        SetFocus(update_);
    }
}

// 有新版本时，菜单里的“关于”跟着变。
void SettingsPage::RefreshMenu() const {
    const UpdateStatus status = updater_.Status();
    const bool available = !status.version.empty() && status.state != UpdateStatus::State::kInstalled;
    const wchar_t* const text = available ? kAboutNewVersion : kMenu[kAbout];
    if (SendMessageW(menu_, LB_GETTEXTLEN, kAbout, 0) != lstrlenW(text)) {
        SendMessageW(menu_, LB_DELETESTRING, kAbout, 0);
        SendMessageW(menu_, LB_INSERTSTRING, kAbout, reinterpret_cast<LPARAM>(text));
        SendMessageW(menu_, LB_SETCURSEL, section_, 0);
    }
}

// 工程路径和版本要读磁盘，放到后台取，取到后再更新一次。
void SettingsPage::RequestFacts() {
    background_.Post([facts = facts_, window = window_, title = ide::WindowTitle(ide_window_)] {
        const std::wstring project = ProjectPath(title).value_or(L"");
        const Config config = LoadConfig();
        const std::wstring problem = FromUtf8(project::Enable());
        {
            const std::lock_guard lock(facts->mutex);
            facts->project = project;
            facts->ide_problem = problem;
            facts->checked = true;
            facts->allow_save = config.allow_save;
            facts->allow_run = config.allow_run;
        }
        PostMessageW(window, kRefresh, 0, 0);
    });
}

// ---------------------------------------------------------------- 消息

void SettingsPage::OnShow(bool shown) {
    if (shown) {
        // 标题变化说明打开、关闭或另存了工程。只在页面打开期间关心。
        SetWindowSubclass(ide_window_, IdeWindowProc, kSubclassId, reinterpret_cast<DWORD_PTR>(window_));
        ApplyTheme();
        RequestFacts();
        updater_.CheckDaily();
        PostMessageW(window_, kRefresh, 0, 0);  // 这时窗口还没有真正显示
    } else {
        RemoveWindowSubclass(ide_window_, IdeWindowProc, kSubclassId);
    }
}

void SettingsPage::OnToggleAllow() {
    const bool allow = SendMessageW(allow_, BM_GETCHECK, 0, 0) == BST_CHECKED;
    if (allow) {
        service_.Start();
    } else {
        service_.Stop();
    }
    background_.Post([allow] { EditConfig([&](Config& config) { config.allow_connections = allow; }); });
}

void SettingsPage::OnToggleAllowSave() {
    const bool allow = SendMessageW(allow_save_, BM_GETCHECK, 0, 0) == BST_CHECKED;
    {
        const std::lock_guard lock(facts_->mutex);
        facts_->allow_save = allow;
    }
    background_.Post([allow] { EditConfig([&](Config& config) { config.allow_save = allow; }); });
    RequestFacts();  // 排在写盘后面，写不进去时复选框变回磁盘上的样子
}

void SettingsPage::OnToggleAllowRun() {
    const bool allow = SendMessageW(allow_run_, BM_GETCHECK, 0, 0) == BST_CHECKED;
    {
        const std::lock_guard lock(facts_->mutex);
        facts_->allow_run = allow;
    }
    background_.Post([allow] { EditConfig([&](Config& config) { config.allow_run = allow; }); });
    RequestFacts();  // 同 OnToggleAllowSave
}

void SettingsPage::OnToggleAutoCheck() {
    const bool enabled = SendMessageW(auto_check_, BM_GETCHECK, 0, 0) == BST_CHECKED;
    updater_.SetAutoCheck(enabled);
    background_.Post([enabled] { EditConfig([&](Config& config) { config.check_updates = enabled; }); });
}

void SettingsPage::OnUpdateButton() {
    if (updater_.Status().version.empty()) {
        updater_.Check();
    } else {
        updater_.Install();
    }
}

// 把 source 的文字放进剪贴板，成功后让 note 显示“已复制”。
void SettingsPage::OnCopy(HWND source, HWND note) {
    const std::wstring text = ide::WindowTitle(source);
    const size_t size = (text.size() + 1) * sizeof(wchar_t);
    if (note == copied_) {
        SetText(note, L"");
    }
    const HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, size);
    if (!memory || !OpenClipboard(window_)) {
        GlobalFree(memory);
        return;
    }
    memcpy(GlobalLock(memory), text.c_str(), size);
    GlobalUnlock(memory);
    EmptyClipboard();
    if (SetClipboardData(CF_UNICODETEXT, memory)) {
        SetText(note, L"已复制");
    } else {
        GlobalFree(memory);
    }
    CloseClipboard();
}

// 用默认浏览器打开网址，url 为空时打开日志文件夹。
void SettingsPage::OpenInShell(const wchar_t* url) {
    background_.Post([url] {
        const std::wstring target = url ? url : LogFolder();
        const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        ShellExecuteW(nullptr, L"open", target.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        if (SUCCEEDED(com)) {
            CoUninitialize();
        }
    });
}

void SettingsPage::DrawMenuItem(const DRAWITEMSTRUCT& item) const {
    const bool selected = item.itemState & ODS_SELECTED;
    const Palette* const colors = theme_.colors();
    RECT rect = item.rcItem;
    if (colors) {
        const bool hot = static_cast<int>(item.itemID) == theme_.hot_item();
        Theme::Fill(item.hDC, rect, selected ? colors->accent : hot ? colors->hot : colors->field);
    } else {
        FillRect(item.hDC, &rect, GetSysColorBrush(selected ? COLOR_HIGHLIGHT : COLOR_WINDOW));
    }
    if (item.itemID < kSectionCount) {
        SetBkMode(item.hDC, TRANSPARENT);
        SetTextColor(item.hDC, colors ? (selected ? colors->accent_text : colors->text)
                                      : GetSysColor(selected ? COLOR_HIGHLIGHTTEXT : COLOR_WINDOWTEXT));
        rect.left += Scale(5);
        wchar_t text[32] = L"";
        if (SendMessageW(menu_, LB_GETTEXTLEN, item.itemID, 0) < 32) {
            SendMessageW(menu_, LB_GETTEXT, item.itemID, reinterpret_cast<LPARAM>(text));
        }
        DrawTextW(item.hDC, text, -1, &rect, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
    }
    if ((item.itemState & ODS_FOCUS) && !(item.itemState & ODS_NOFOCUSRECT)) {
        if (colors) {
            Theme::Focus(item.hDC, item.rcItem);
        } else {
            SetTextColor(item.hDC, GetSysColor(COLOR_WINDOWTEXT));
            SetBkColor(item.hDC, GetSysColor(COLOR_WINDOW));
            DrawFocusRect(item.hDC, &item.rcItem);
        }
    }
}

void SettingsPage::DrawLink(const DRAWITEMSTRUCT& item) const {
    const Palette* const colors = theme_.colors();
    RECT rect = item.rcItem;
    if (colors) {
        Theme::Fill(item.hDC, rect, colors->back);
    } else {
        FillRect(item.hDC, &rect, GetSysColorBrush(COLOR_BTNFACE));
    }
    SetBkMode(item.hDC, TRANSPARENT);
    SetTextColor(item.hDC, colors ? colors->link : GetSysColor(COLOR_HOTLIGHT));
    const HGDIOBJ old = SelectObject(item.hDC, link_font_);
    DrawTextW(item.hDC, ide::WindowTitle(item.hwndItem).c_str(), -1, &rect, DT_NOPREFIX | DT_WORDBREAK | DT_EDITCONTROL);
    SelectObject(item.hDC, old);
    if ((item.itemState & ODS_FOCUS) && !(item.itemState & ODS_NOFOCUSRECT)) {
        if (colors) {
            Theme::Focus(item.hDC, item.rcItem);
        } else {
            SetTextColor(item.hDC, GetSysColor(COLOR_WINDOWTEXT));
            SetBkColor(item.hDC, GetSysColor(COLOR_BTNFACE));
            DrawFocusRect(item.hDC, &item.rcItem);
        }
    }
}

LRESULT SettingsPage::OnColor(HDC dc, HWND control) const {
    const Palette* const colors = theme_.colors();
    const COLORREF ok = colors ? colors->ok : kRunningColor;
    COLORREF color = colors ? colors->text : GetSysColor(COLOR_BTNTEXT);
    if (control == service_text_ && service_.Status().state == ServiceStatus::State::kRunning) {
        color = ok;
    } else if (control == update_text_) {
        const UpdateStatus::State state = updater_.Status().state;
        if (state == UpdateStatus::State::kUpToDate || state == UpdateStatus::State::kInstalled) {
            color = ok;
        }
    } else if (control == port_note_) {
        color = colors ? colors->dim : GetSysColor(COLOR_GRAYTEXT);
    }
    SetTextColor(dc, color);
    if (colors) {
        const bool field = control == command_ || control == menu_;
        SetBkColor(dc, field ? colors->field : colors->back);
        return reinterpret_cast<LRESULT>(field ? theme_.field_brush() : theme_.back_brush());
    }
    SetBkColor(dc, GetSysColor(COLOR_BTNFACE));
    return reinterpret_cast<LRESULT>(GetSysColorBrush(COLOR_BTNFACE));
}

// 有变化或者控件的颜色被别人改过时，把配色重新设上去并整页重画。
void SettingsPage::ApplyTheme() {
    const bool changed = theme_.Load();
    theme_.Apply();
    if (changed || theme_.colors()) {
        RedrawWindow(window_, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_FRAME | RDW_ALLCHILDREN);
    }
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
        case WM_CTLCOLOREDIT:
        case WM_CTLCOLORLISTBOX:
            if (theme_.colors()) {
                return OnColor(reinterpret_cast<HDC>(wparam), control);
            }
            break;
        case WM_ERASEBKGND:
            if (theme_.colors()) {
                RECT client;
                GetClientRect(window_, &client);
                FillRect(reinterpret_cast<HDC>(wparam), &client, theme_.back_brush());
                return 1;
            }
            break;
        case WM_THEMECHANGED:
            // eide 切换主题时会对进程里的窗口调 SetWindowTheme，我们收到的就是这个。等它全部做完再读。
            PostMessageW(window_, kThemeCheck, TRUE, 0);
            break;
        case kThemeCheck:
            if (IsWindowVisible(window_) && (wparam || theme_.Changed())) {
                ApplyTheme();
            }
            return 0;
        case WM_DRAWITEM: {
            const auto& item = *reinterpret_cast<const DRAWITEMSTRUCT*>(lparam);
            if (item.hwndItem == menu_) {
                DrawMenuItem(item);
            } else {
                DrawLink(item);
            }
            return TRUE;
        }
        case WM_SETCURSOR:
            if (IsLink(reinterpret_cast<HWND>(wparam))) {
                SetCursor(LoadCursorW(nullptr, MAKEINTRESOURCEW(32649)));  // IDC_HAND
                return TRUE;
            }
            break;
        case WM_COMMAND:
            if (control == menu_ && HIWORD(wparam) == LBN_SELCHANGE) {
                Select(static_cast<Section>(SendMessageW(menu_, LB_GETCURSEL, 0, 0)));
            } else if (control == allow_) {
                OnToggleAllow();
            } else if (control == allow_save_) {
                OnToggleAllowSave();
            } else if (control == allow_run_) {
                OnToggleAllowRun();
            } else if (control == tool_ && HIWORD(wparam) == CBN_SELCHANGE) {
                Refresh();
            } else if (control == copy_) {
                OnCopy(command_, copied_);
            } else if (control == copy_problem_) {
                OnCopy(version_text_, copy_problem_);
                Layout();
            } else if (control == open_logs_) {
                OpenInShell(nullptr);
            } else if (control == update_) {
                OnUpdateButton();
            } else if (control == auto_check_) {
                OnToggleAutoCheck();
            } else if (IsLink(control) && HIWORD(wparam) == BN_CLICKED) {  // 双击时还会再通知一次，不能打开两遍
                OpenInShell(control == home_ ? kHomeUrl : kReleasesUrl);
            }
            return 0;
        case WM_DESTROY:
            // 提示条是弹出窗口，系统把它的所有者设成 IDE 主窗口，不会随页面一起销毁。留着的话，
            // 用户取消勾选 ELinker 以后，它收到消息就跳进已经卸载的代码，IDE 直接退出。
            DestroyWindow(tooltip_);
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
LRESULT CALLBACK SettingsPage::ControlProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam, UINT_PTR,
                                           DWORD_PTR kind) {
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
            if (wparam == VK_RETURN &&
                (kind == kLinkControl || (DefSubclassProc(window, WM_GETDLGCODE, 0, 0) & kPushButton))) {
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
    } else if (message == WM_SIZE || message == LVM_UPDATE || message == LVM_SETITEMW) {
        // eide 改完配置会给主窗口发 WM_SIZE；它的设置程序发后两个消息（借用了列表视图的消息号）。
        PostMessageW(reinterpret_cast<HWND>(page), kThemeCheck, FALSE, 0);
    }
    return result;
}
