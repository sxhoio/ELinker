#include "theme.h"

#include <commctrl.h>
#include <uxtheme.h>

#include <algorithm>
#include <cstdio>

#include "ide.h"

namespace {

constexpr int kCheckGap = 2;  // 复选框和文字之间

FILETIME WriteTime(const std::wstring& file) {
    WIN32_FILE_ATTRIBUTE_DATA data{};
    return GetFileAttributesExW(file.c_str(), GetFileExInfoStandard, &data) ? data.ftLastWriteTime : FILETIME{};
}

// eide 目录里的配置文件夹，以反斜杠结尾；eide 没有在运行时返回空。
std::wstring EideDataFolder() {
    const HMODULE library = GetModuleHandleW(L"iDraw.fne");
    // iControls.dll 是它负责画界面的插件，没加载说明界面没有换肤。
    if (!library || !GetModuleHandleW(L"iControls.dll")) {
        return {};
    }
    wchar_t path[MAX_PATH];
    const DWORD length = GetModuleFileNameW(library, path, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) {
        return {};
    }
    std::wstring folder(path, length);
    folder.resize(folder.find_last_of(L'\\') + 1);
    return folder + L"iDraw\\data\\";
}

std::wstring ReadValue(const std::wstring& file, const wchar_t* section, const wchar_t* key, const wchar_t* fallback) {
    wchar_t value[MAX_PATH];
    const DWORD length = GetPrivateProfileStringW(section, key, fallback, value, MAX_PATH, file.c_str());
    return std::wstring(value, length);
}

// 认得 eide 写颜色的几种格式：RGB(r,g,b)、ARGB(a,r,g,b)、r,g,b。
std::optional<COLORREF> ParseColor(const std::wstring& value) {
    int a = 0, r = 0, g = 0, b = 0;
    if (swscanf_s(value.c_str(), L" %*1[Aa]%*1[Rr]%*1[Gg]%*1[Bb] ( %d , %d , %d , %d", &a, &r, &g, &b) != 4 &&
        swscanf_s(value.c_str(), L" %*1[Rr]%*1[Gg]%*1[Bb] ( %d , %d , %d", &r, &g, &b) != 3 &&
        swscanf_s(value.c_str(), L" %d , %d , %d", &r, &g, &b) != 3) {
        return std::nullopt;
    }
    if (r < 0 || r > 255 || g < 0 || g > 255 || b < 0 || b > 255) {
        return std::nullopt;
    }
    return RGB(r, g, b);
}

// 亮度，0 到 255。
int Brightness(COLORREF color) {
    return (GetRValue(color) * 299 + GetGValue(color) * 587 + GetBValue(color) * 114) / 1000;
}

// 两种颜色叠在一起看得清。
bool Distinct(COLORREF a, COLORREF b) {
    const int difference = Brightness(a) - Brightness(b);
    return difference >= 80 || difference <= -80;
}

// from 向 to 靠近 percent%。
COLORREF Mix(COLORREF from, COLORREF to, int percent) {
    const auto channel = [&](int a, int b) { return static_cast<BYTE>(a + (b - a) * percent / 100); };
    return RGB(channel(GetRValue(from), GetRValue(to)), channel(GetGValue(from), GetGValue(to)),
               channel(GetBValue(from), GetBValue(to)));
}

std::optional<Palette> ReadPalette(const std::wstring& color_file) {
    const auto read = [&](const wchar_t* key) { return ParseColor(ReadValue(color_file, L"Basics", key, L"")); };
    const auto back = read(L"crBack"), text = read(L"crText");
    // 底色和文字分不开的配色没法用。
    if (!back || !text || !Distinct(*back, *text)) {
        return std::nullopt;
    }
    const bool dark = Brightness(*back) < 128;
    Palette p{};
    p.dark = dark;
    p.back = *back;
    p.text = *text;
    p.dim = Mix(*back, *text, 65);
    p.disabled = Mix(*back, *text, 45);
    p.field = read(L"crMenuback").value_or(*back);
    if (!Distinct(p.field, p.text)) {
        p.field = *back;
    }
    p.border = read(L"crMenu").value_or(Mix(*back, *text, 25));
    p.outline = Mix(*back, *text, 45);
    p.button = Mix(*back, *text, 7);
    p.hot = Mix(*back, *text, 17);
    p.pressed = Mix(*back, *text, 27);
    p.accent = read(L"crBorder").value_or(RGB(0, 122, 204));
    p.accent_text = Brightness(p.accent) < 150 ? RGB(255, 255, 255) : RGB(0, 0, 0);
    p.link = dark ? RGB(85, 170, 255) : RGB(0, 102, 204);
    p.ok = dark ? RGB(108, 204, 108) : RGB(0, 128, 0);
    return p;
}

// 焦点框：键盘操作过才显示，和系统控件一样。
bool ShowsFocus(HWND window) {
    return GetFocus() == window && !(SendMessageW(window, WM_QUERYUISTATE, 0, 0) & UISF_HIDEFOCUS);
}

// 这些消息里系统控件可能不经过 WM_PAINT 就直接画，之后要马上按我们的样子重画。
bool PaintsDirectly(Theme::Kind kind, HWND window, UINT message) {
    switch (message) {
        case WM_SETFOCUS:
        case WM_KILLFOCUS:
        case WM_ENABLE:
        case WM_SETTEXT:
        case WM_UPDATEUISTATE:
        case WM_LBUTTONDOWN:
        case WM_LBUTTONUP:
        case WM_LBUTTONDBLCLK:
        case WM_CAPTURECHANGED:
        case WM_KEYDOWN:
        case WM_KEYUP:
            return true;
        case WM_MOUSEMOVE:
            return GetCapture() == window;
    }
    if (kind == Theme::kCombo) {
        return message == CB_SETCURSEL || message == CB_SHOWDROPDOWN || message == WM_COMMAND || message == WM_MOUSEWHEEL;
    }
    return message == BM_SETSTATE || message == BM_SETCHECK || message == BM_SETSTYLE || message == BM_CLICK;
}

}  // namespace

Theme::~Theme() {
    DeleteObject(back_brush_);
    DeleteObject(field_brush_);
}

void Theme::Fill(HDC dc, const RECT& rect, COLORREF color) {
    SetBkColor(dc, color);
    ExtTextOutW(dc, 0, 0, ETO_OPAQUE, &rect, nullptr, 0, nullptr);
}

void Theme::Frame(HDC dc, const RECT& rect, COLORREF color) {
    Fill(dc, {rect.left, rect.top, rect.right, rect.top + 1}, color);
    Fill(dc, {rect.left, rect.bottom - 1, rect.right, rect.bottom}, color);
    Fill(dc, {rect.left, rect.top, rect.left + 1, rect.bottom}, color);
    Fill(dc, {rect.right - 1, rect.top, rect.right, rect.bottom}, color);
}

// DrawFocusRect 把画刷和原来的像素异或，给黑白两色才是隔点反色；给主题的颜色会画成很重的黑白虚线。
void Theme::Focus(HDC dc, const RECT& rect) {
    SetTextColor(dc, RGB(0, 0, 0));
    SetBkColor(dc, RGB(255, 255, 255));
    DrawFocusRect(dc, &rect);
}

void Theme::Add(HWND control, Kind kind) {
    controls_.emplace_back(control, kind);
    SetWindowSubclass(control, ControlProc, kind, reinterpret_cast<DWORD_PTR>(this));
}

bool Theme::Load() {
    const std::optional<Palette> old = std::exchange(palette_, std::nullopt);
    config_file_.clear();
    color_file_.clear();
    if (const std::wstring folder = EideDataFolder(); !folder.empty()) {
        config_file_ = folder + L"config.ini";
        config_time_ = WriteTime(config_file_);
        if (config_time_.dwLowDateTime || config_time_.dwHighDateTime) {
            // 缺省值和 eide 自己的一样。
            const std::wstring name = ReadValue(config_file_, L"Theme", L"name", L"黑色主题");
            const std::wstring file = ReadValue(config_file_, L"Theme", name.c_str(), L"DefaultTheme.ini");
            color_file_ = folder + (file.empty() ? L"DefaultTheme.ini" : file);
            color_time_ = WriteTime(color_file_);
            palette_ = ReadPalette(color_file_);
        }
    }
    DeleteObject(back_brush_);
    DeleteObject(field_brush_);
    back_brush_ = palette_ ? CreateSolidBrush(palette_->back) : nullptr;
    field_brush_ = palette_ ? CreateSolidBrush(palette_->field) : nullptr;
    return palette_ != old;
}

bool Theme::Changed() const {
    if (config_file_.empty()) {
        return false;
    }
    const FILETIME config = WriteTime(config_file_);
    if (CompareFileTime(&config, &config_time_) != 0) {
        return true;
    }
    if (color_file_.empty()) {
        return false;
    }
    const FILETIME color = WriteTime(color_file_);
    return CompareFileTime(&color, &color_time_) != 0;
}

void Theme::Apply() {
    if (!palette_ && !applied_) {
        return;  // 从来没改过控件的设置
    }
    applied_ = palette_.has_value();
    for (const auto& [window, kind] : controls_) {
        if (kind == kList) {
            // 深色时滚动条要换成深色的视觉样式。换样式会让 eide 重设列表的颜色，所以放在设颜色之前。
            SetWindowTheme(window, palette_ && palette_->dark ? L"DarkMode_Explorer" : nullptr, nullptr);
            const COLORREF back = palette_ ? palette_->field : GetSysColor(COLOR_WINDOW);
            SendMessageW(window, LVM_SETBKCOLOR, 0, static_cast<LPARAM>(back));
            SendMessageW(window, LVM_SETTEXTBKCOLOR, 0, static_cast<LPARAM>(back));
            SendMessageW(window, LVM_SETTEXTCOLOR, 0,
                         static_cast<LPARAM>(palette_ ? palette_->text : GetSysColor(COLOR_WINDOWTEXT)));
        } else if (kind == kTooltip) {
            // IDE 用的是带视觉样式的通用控件，不关掉样式的话提示框不理会这两个颜色。
            SetWindowTheme(window, palette_ ? L"" : nullptr, palette_ ? L"" : nullptr);
            SendMessageW(window, TTM_SETTIPBKCOLOR, palette_ ? palette_->field : GetSysColor(COLOR_INFOBK), 0);
            SendMessageW(window, TTM_SETTIPTEXTCOLOR, palette_ ? palette_->text : GetSysColor(COLOR_INFOTEXT), 0);
        }
    }
}

// ---------------------------------------------------------------- 绘制

void Theme::DrawCheckBox(HWND window, HDC dc) const {
    const Palette& colors = *palette_;
    RECT client;
    GetClientRect(window, &client);
    Fill(dc, client, colors.back);
    const HGDIOBJ old = SelectObject(dc, reinterpret_cast<HFONT>(SendMessageW(window, WM_GETFONT, 0, 0)));
    TEXTMETRICW metrics;
    GetTextMetricsW(dc, &metrics);

    const bool checked = SendMessageW(window, BM_GETCHECK, 0, 0) == BST_CHECKED;
    const bool pushed = SendMessageW(window, BM_GETSTATE, 0, 0) & BST_PUSHED;
    const bool hot = hot_ == window;
    const bool focused = ShowsFocus(window);
    const int size = GetSystemMetrics(SM_CXMENUCHECK) - 2;
    const int top = std::max<int>((metrics.tmHeight - size) / 2, 0);
    const RECT box{0, top, size, top + size};
    if (checked) {
        Fill(dc, box, colors.accent);
        // 停在上面时描一圈文字色，打了钩也看得出来。
        Frame(dc, box, hot || pushed ? colors.text : colors.accent);
        const int unit = std::max(size / 13, 1);
        constexpr int kMark[] = {5, 6, 7, 6, 5, 4, 3};  // 对勾每一列的起点
        for (int i = 0; i < 7; ++i) {
            const int x = (3 + i) * unit;
            Fill(dc, {x, top + kMark[i] * unit, x + unit, top + (kMark[i] + 3) * unit}, colors.accent_text);
        }
    } else {
        Fill(dc, box, pushed ? colors.pressed : hot ? colors.hot : colors.field);
        Frame(dc, box, hot || pushed || focused ? colors.accent : colors.outline);
    }

    const std::wstring text = ide::WindowTitle(window);
    RECT rect{GetSystemMetrics(SM_CXMENUCHECK) + kCheckGap, 0, client.right, client.bottom};
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, IsWindowEnabled(window) ? colors.text : colors.disabled);
    DrawTextW(dc, text.c_str(), -1, &rect, DT_NOPREFIX | DT_WORDBREAK);
    if (focused) {
        RECT around = rect;
        DrawTextW(dc, text.c_str(), -1, &around, DT_NOPREFIX | DT_WORDBREAK | DT_CALCRECT);
        // 左右和下边让出一像素，虚线不压字。
        --around.left;
        around.right = std::min(around.right + 1, client.right);
        around.bottom = std::min(around.bottom + 1, client.bottom);
        Focus(dc, around);
    }
    SelectObject(dc, old);
}

void Theme::DrawButton(HWND window, HDC dc) const {
    const Palette& colors = *palette_;
    RECT rect;
    GetClientRect(window, &rect);
    const bool enabled = IsWindowEnabled(window);
    const bool pushed = enabled && (SendMessageW(window, BM_GETSTATE, 0, 0) & BST_PUSHED);
    const bool hot = enabled && hot_ == window;
    const bool focused = ShowsFocus(window);
    Fill(dc, rect, !enabled ? colors.back : pushed ? colors.pressed : hot ? colors.hot : colors.button);
    Frame(dc, rect, !enabled ? colors.border : hot || pushed || focused ? colors.accent : colors.outline);

    const HGDIOBJ old = SelectObject(dc, reinterpret_cast<HFONT>(SendMessageW(window, WM_GETFONT, 0, 0)));
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, enabled ? colors.text : colors.disabled);
    DrawTextW(dc, ide::WindowTitle(window).c_str(), -1, &rect, DT_NOPREFIX | DT_SINGLELINE | DT_CENTER | DT_VCENTER);
    if (focused) {
        InflateRect(&rect, -3, -3);
        Focus(dc, rect);
    }
    SelectObject(dc, old);
}

void Theme::DrawCombo(HWND window, HDC dc) const {
    const Palette& colors = *palette_;
    RECT rect;
    GetClientRect(window, &rect);
    const bool dropped = SendMessageW(window, CB_GETDROPPEDSTATE, 0, 0) != 0;
    const bool hot = hot_ == window;
    const bool focused = ShowsFocus(window);
    const int arrow = GetSystemMetrics(SM_CXVSCROLL);
    Fill(dc, rect, colors.field);
    Fill(dc, {rect.right - arrow, rect.top, rect.right, rect.bottom},
         dropped ? colors.pressed : hot ? colors.hot : colors.button);
    Frame(dc, rect, dropped || hot || focused ? colors.accent : colors.outline);
    const int x = rect.right - arrow / 2 - 1;
    const int y = (rect.bottom - 4) / 2;
    for (int i = 0; i < 4; ++i) {  // 向下的三角
        Fill(dc, {x - 3 + i, y + i, x + 4 - i, y + i + 1}, colors.text);
    }

    const LRESULT selected = SendMessageW(window, CB_GETCURSEL, 0, 0);
    wchar_t text[64] = L"";
    if (selected >= 0 && SendMessageW(window, CB_GETLBTEXTLEN, selected, 0) < 64) {
        SendMessageW(window, CB_GETLBTEXT, selected, reinterpret_cast<LPARAM>(text));
    }
    const HGDIOBJ old = SelectObject(dc, reinterpret_cast<HFONT>(SendMessageW(window, WM_GETFONT, 0, 0)));
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, colors.text);
    RECT label{rect.left + 4, rect.top, rect.right - arrow - 2, rect.bottom};
    DrawTextW(dc, text, -1, &label, DT_NOPREFIX | DT_SINGLELINE | DT_VCENTER);
    if (focused && !dropped) {
        label.left -= 2;
        InflateRect(&label, 0, -3);
        Focus(dc, label);
    }
    SelectObject(dc, old);
}

void Theme::DrawHeader(HWND window, HDC dc) const {
    const Palette& colors = *palette_;
    RECT client;
    GetClientRect(window, &client);
    Fill(dc, client, colors.button);
    const HGDIOBJ old = SelectObject(dc, reinterpret_cast<HFONT>(SendMessageW(window, WM_GETFONT, 0, 0)));
    SetBkMode(dc, TRANSPARENT);
    const LRESULT count = SendMessageW(window, HDM_GETITEMCOUNT, 0, 0);
    for (LRESULT i = 0; i < count; ++i) {
        RECT rect;
        wchar_t text[64] = L"";
        HDITEMW item{};
        item.mask = HDI_TEXT;
        item.pszText = text;
        item.cchTextMax = 64;
        SendMessageW(window, HDM_GETITEMRECT, static_cast<WPARAM>(i), reinterpret_cast<LPARAM>(&rect));
        SendMessageW(window, HDM_GETITEMW, static_cast<WPARAM>(i), reinterpret_cast<LPARAM>(&item));
        Fill(dc, {rect.right - 1, rect.top, rect.right, rect.bottom}, colors.border);
        rect.left += 6;
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, colors.text);
        DrawTextW(dc, item.pszText, -1, &rect, DT_NOPREFIX | DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
    }
    Fill(dc, {client.left, client.bottom - 1, client.right, client.bottom}, colors.border);
    SelectObject(dc, old);
}

// 盖掉系统画的立体边框：外面一圈边框色，里面一圈底色。dc 是整个窗口的。
void Theme::DrawEdge(HWND window, HDC dc) const {
    RECT rect;
    GetWindowRect(window, &rect);
    rect = {0, 0, rect.right - rect.left, rect.bottom - rect.top};
    Frame(dc, rect, palette_->border);
    InflateRect(&rect, -1, -1);
    Frame(dc, rect, palette_->field);
}

// 分隔线：整个控件只有最上面一行是边框色，其余是底色。系统的蚀刻线画在非客户区，所以 dc 是整个窗口的。
void Theme::DrawLine(HWND window, HDC dc) const {
    RECT rect;
    GetWindowRect(window, &rect);
    rect = {0, 0, rect.right - rect.left, rect.bottom - rect.top};
    Fill(dc, rect, palette_->back);
    Fill(dc, {rect.left, rect.top, rect.right, rect.top + 1}, palette_->border);
}

void Theme::Draw(HWND window, Kind kind, HDC dc) const {
    switch (kind) {
        case kCheckBox: DrawCheckBox(window, dc); break;
        case kButton: DrawButton(window, dc); break;
        case kCombo: DrawCombo(window, dc); break;
        case kHeader: DrawHeader(window, dc); break;
        case kLine: break;  // 客户区高度是 0，两行都在非客户区，由 DrawLine 画
        default: break;
    }
}

// ---------------------------------------------------------------- 消息

void Theme::Hover(HWND window) {
    if (hot_ == window) {
        return;
    }
    const HWND old = std::exchange(hot_, window);
    hot_item_ = -1;
    TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, window, 0};
    TrackMouseEvent(&track);
    if (old) {
        InvalidateRect(old, nullptr, FALSE);
    }
    InvalidateRect(window, nullptr, FALSE);
}

void Theme::Leave(HWND window) {
    if (hot_ == window) {
        hot_ = nullptr;
        hot_item_ = -1;
        InvalidateRect(window, nullptr, FALSE);
    }
}

LRESULT Theme::OnMessage(HWND window, Kind kind, UINT message, WPARAM wparam, LPARAM lparam) {
    const bool painted = kind == kCheckBox || kind == kButton || kind == kCombo || kind == kHeader || kind == kLine;
    const bool edged = kind == kMenu || kind == kEdit || kind == kList || kind == kLine;
    switch (message) {
        case WM_MOUSEMOVE:
            if (kind == kCheckBox || kind == kButton || kind == kCombo || kind == kMenu) {
                Hover(window);
                if (kind == kMenu) {
                    const LRESULT hit = SendMessageW(window, LB_ITEMFROMPOINT, 0, lparam);
                    const int item = HIWORD(hit) ? -1 : LOWORD(hit);
                    if (item != hot_item_) {
                        hot_item_ = item;
                        InvalidateRect(window, nullptr, FALSE);
                    }
                }
            }
            break;
        case WM_MOUSELEAVE:
            Leave(window);
            break;
        case WM_ERASEBKGND:
            if (painted) {
                return 1;
            }
            break;
        case WM_PAINT:
            if (painted) {
                if (wparam) {
                    Draw(window, kind, reinterpret_cast<HDC>(wparam));
                } else {
                    PAINTSTRUCT paint;
                    Draw(window, kind, BeginPaint(window, &paint));
                    EndPaint(window, &paint);
                }
                return 0;
            }
            break;
        case WM_PRINTCLIENT:
            if (painted) {
                Draw(window, kind, reinterpret_cast<HDC>(wparam));
                return 0;
            }
            break;
        case WM_NCPAINT:
            if (edged) {
                const LRESULT result = DefSubclassProc(window, message, wparam, lparam);  // 滚动条还要它画
                const HDC dc = GetWindowDC(window);
                kind == kLine ? DrawLine(window, dc) : DrawEdge(window, dc);
                ReleaseDC(window, dc);
                return result;
            }
            break;
        case WM_PRINT:
            if (edged && (lparam & PRF_NONCLIENT)) {
                const LRESULT result = DefSubclassProc(window, message, wparam, lparam);
                const HDC dc = reinterpret_cast<HDC>(wparam);
                kind == kLine ? DrawLine(window, dc) : DrawEdge(window, dc);
                return result;
            }
            break;
        case WM_CTLCOLORLISTBOX:  // 下拉框展开的列表
            if (kind == kCombo) {
                SetTextColor(reinterpret_cast<HDC>(wparam), palette_->text);
                SetBkColor(reinterpret_cast<HDC>(wparam), palette_->field);
                return reinterpret_cast<LRESULT>(field_brush_);
            }
            break;
    }
    const LRESULT result = DefSubclassProc(window, message, wparam, lparam);
    if ((kind == kCheckBox || kind == kButton || kind == kCombo) && PaintsDirectly(kind, window, message)) {
        RedrawWindow(window, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
    }
    return result;
}

LRESULT CALLBACK Theme::ControlProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam, UINT_PTR kind,
                                    DWORD_PTR self_param) {
    auto* const self = reinterpret_cast<Theme*>(self_param);
    if (message == WM_NCDESTROY) {
        RemoveWindowSubclass(window, ControlProc, kind);
    } else if (self->palette_) {
        return self->OnMessage(window, static_cast<Kind>(kind), message, wparam, lparam);
    }
    return DefSubclassProc(window, message, wparam, lparam);
}
