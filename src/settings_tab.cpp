#include "settings_tab.h"

#include <algorithm>

#include "ide.h"

namespace {

constexpr UINT_PTR kSubclassId = 1;

// IDE 的页签图标是 16 像素宽、以这个颜色为透明色的位图。
constexpr COLORREF kTransparent = RGB(192, 192, 192);

struct Block {
    RECT rect;
    COLORREF color;
};

// 图标：左右两个半环，中间一横。
constexpr Block kIcon[] = {
    {{1, 4, 9, 6}, RGB(0, 0, 128)},     {{1, 6, 3, 10}, RGB(0, 0, 128)},     {{1, 10, 9, 12}, RGB(0, 0, 128)},
    {{7, 4, 15, 6}, RGB(0, 128, 128)},  {{13, 6, 15, 10}, RGB(0, 128, 128)}, {{7, 10, 15, 12}, RGB(0, 128, 128)},
    {{5, 7, 11, 9}, RGB(0, 0, 0)},
};

// 画出图标并加到页签控件的图像列表，返回序号；没有图像列表时返回 -1。
int AddIcon(HIMAGELIST images) {
    int width = 0, height = 0;
    if (!images || !ImageList_GetIconSize(images, &width, &height)) {
        return -1;
    }
    const HDC screen = GetDC(nullptr);
    const HDC dc = CreateCompatibleDC(screen);
    const HBITMAP bitmap = CreateCompatibleBitmap(screen, width, height);
    const HGDIOBJ old = SelectObject(dc, bitmap);
    const auto fill = [&](const RECT& rect, COLORREF color) {
        SetBkColor(dc, color);
        ExtTextOutW(dc, 0, 0, ETO_OPAQUE, &rect, nullptr, 0, nullptr);
    };
    fill({0, 0, width, height}, kTransparent);
    for (const Block& block : kIcon) {
        fill(block.rect, block.color);
    }
    SelectObject(dc, old);
    const int index = ImageList_AddMasked(images, bitmap, kTransparent);
    DeleteObject(bitmap);
    DeleteDC(dc);
    ReleaseDC(nullptr, screen);
    return index;
}

// 字体是横排时返回空；是旋转过的竖排字体时返回它的横排副本，由调用者删除。
HFONT CreateUprightFont(HFONT font) {
    LOGFONTW logfont{};
    if (!GetObjectW(font, sizeof(logfont), &logfont) || (!logfont.lfEscapement && logfont.lfFaceName[0] != L'@')) {
        return nullptr;
    }
    logfont.lfEscapement = logfont.lfOrientation = 0;
    if (logfont.lfFaceName[0] == L'@') {
        wmemmove(logfont.lfFaceName, logfont.lfFaceName + 1, LF_FACESIZE - 1);
    }
    return CreateFontIndirectW(&logfont);
}

}  // namespace

SettingsTab::SettingsTab(HWND ide_window, HWND work_bar, McpService& service, Background& background, Updater& updater)
    : ide_window_(ide_window), service_(service), background_(background), updater_(updater), work_bar_(work_bar) {
    if (!work_bar_) {
        return;
    }
    SetWindowSubclass(work_bar_, WorkBarProc, kSubclassId, reinterpret_cast<DWORD_PTR>(this));
    for (const int id : ide::kWorkBarTabIds) {
        Insert(GetDlgItem(work_bar_, id));
    }
    Update(ActiveTab());
    RearrangeWorkBar();
}

SettingsTab::~SettingsTab() {
    if (!IsWindow(work_bar_)) {
        return;  // IDE 退出时窗口可能已经没有了，子类化随窗口一起消失
    }
    for (const int id : ide::kWorkBarTabIds) {
        Remove(GetDlgItem(work_bar_, id));
    }
    RemoveWindowSubclass(work_bar_, WorkBarProc, kSubclassId);
    RearrangeWorkBar();
    page_.reset();  // 页面里的控件还在用下面的字体
    if (upright_font_) {
        DeleteObject(upright_font_);
    }
}

void SettingsTab::Open() {
    if (!work_bar_) {
        return;
    }
    if (!IsWindowVisible(work_bar_)) {
        ide::ToggleWorkBar();
    }
    const HWND tab = ActiveTab();
    TabCtrl_SetCurSel(tab, Index(tab));
    NotifySelected(tab);
    if (page_) {
        page_->Open();
    }
}

void SettingsTab::Insert(HWND tab) {
    wchar_t text[] = L"ELinker";
    TCITEMW item{};
    item.mask = TCIF_TEXT | TCIF_IMAGE | TCIF_PARAM;
    item.pszText = text;
    item.iImage = AddIcon(TabCtrl_GetImageList(tab));
    item.lParam = reinterpret_cast<LPARAM>(this);
    SendMessageW(tab, TCM_INSERTITEMW, static_cast<WPARAM>(TabCtrl_GetItemCount(tab)), reinterpret_cast<LPARAM>(&item));
    SetWindowSubclass(tab, TabProc, kSubclassId, reinterpret_cast<DWORD_PTR>(this));
}

void SettingsTab::Remove(HWND tab) {
    RemoveWindowSubclass(tab, TabProc, kSubclassId);
    const int index = Index(tab);
    if (index < 0) {
        return;
    }
    if (IsSelected(tab)) {
        TabCtrl_SetCurSel(tab, ide_page_);
        if (tab == ActiveTab()) {
            NotifySelected(tab);
        }
    }
    TCITEMW item{};
    item.mask = TCIF_IMAGE;
    SendMessageW(tab, TCM_GETITEMW, static_cast<WPARAM>(index), reinterpret_cast<LPARAM>(&item));
    TabCtrl_DeleteItem(tab, index);
    TabCtrl_RemoveImage(tab, item.iImage);
}

int SettingsTab::Index(HWND tab) const {
    // 别的插件也可能增删页签，所以每次按标记找，不记序号。
    for (int i = TabCtrl_GetItemCount(tab) - 1; i >= 0; --i) {
        TCITEMW item{};
        item.mask = TCIF_PARAM;
        SendMessageW(tab, TCM_GETITEMW, static_cast<WPARAM>(i), reinterpret_cast<LPARAM>(&item));
        if (item.lParam == reinterpret_cast<LPARAM>(this)) {
            return i;
        }
    }
    return -1;
}

// 用代码切换页签时控件不发通知，补发一个，效果和用户点击一样。
void SettingsTab::NotifySelected(HWND tab) const {
    NMHDR notify{tab, static_cast<UINT_PTR>(GetDlgCtrlID(tab)), static_cast<UINT>(TCN_SELCHANGE)};
    SendMessageW(work_bar_, WM_NOTIFY, notify.idFrom, reinterpret_cast<LPARAM>(&notify));
}

bool SettingsTab::IsSelected(HWND tab) const {
    const int index = Index(tab);
    return index >= 0 && TabCtrl_GetCurSel(tab) == index;
}

HWND SettingsTab::ActiveTab() const {
    // IDE 只显示两个中的一个。工作夹整体隐藏时 IsWindowVisible 都是假，所以看窗口自己的样式。
    const HWND first = GetDlgItem(work_bar_, ide::kWorkBarTabIds[0]);
    return GetWindowLongW(first, GWL_STYLE) & WS_VISIBLE ? first : GetDlgItem(work_bar_, ide::kWorkBarTabIds[1]);
}

void SettingsTab::RearrangeWorkBar() const {
    // 页签增减可能改变行数，IDE 只在大小变化时重新排列自己的控件，所以补发一次。
    RECT rect;
    GetClientRect(work_bar_, &rect);
    SendMessageW(work_bar_, WM_SIZE, SIZE_RESTORED, MAKELPARAM(rect.right, rect.bottom));
}

void SettingsTab::Update(HWND tab) {
    if (IsSelected(tab)) {
        ShowPage(tab);
        return;
    }
    HidePage();
    if (const int selected = TabCtrl_GetCurSel(tab); selected >= 0 && selected < ide::kWorkBarPageCount) {
        ide_page_ = selected;
    }
}

void SettingsTab::ShowPage(HWND tab) {
    if (!page_) {
        creating_page_ = true;
        page_ = std::make_unique<SettingsPage>(tab, ide_window_, service_, background_, updater_);
        creating_page_ = false;
    }
    // IDE 的控件也是页签控件的子窗口。切回去时由 IDE 自己决定显示哪些。
    for (HWND child = GetWindow(tab, GW_CHILD); child; child = GetWindow(child, GW_HWNDNEXT)) {
        if (child != page_->window()) {
            ShowWindow(child, SW_HIDE);
        }
    }
    if (GetParent(page_->window()) != tab) {
        SetParent(page_->window(), tab);
    }
    PlacePage(tab);
    ShowWindow(page_->window(), SW_SHOWNA);
}

void SettingsTab::HidePage() {
    if (page_) {
        ShowWindow(page_->window(), SW_HIDE);
    }
}

void SettingsTab::PlacePage(HWND tab) const {
    RECT rect;
    GetClientRect(tab, &rect);
    const LONG style = GetWindowLongW(tab, GWL_STYLE);
    if (style & TCS_BUTTONS) {
        // 别的插件（例如 eide）会把页签改成按钮样式，这时 TCM_ADJUSTRECT 算不出内容区，改为自己扣掉页签条。
        // 页签可能不止一行，所以取所有页签的并集。
        RECT strip{};
        for (int i = TabCtrl_GetItemCount(tab) - 1; i >= 0; --i) {
            RECT item;
            if (TabCtrl_GetItemRect(tab, i, &item)) {
                UnionRect(&strip, &strip, &item);
            }
        }
        if (style & TCS_VERTICAL) {
            (style & TCS_RIGHT ? rect.right : rect.left) = style & TCS_RIGHT ? strip.left : strip.right;
        } else {
            (style & TCS_BOTTOM ? rect.bottom : rect.top) = style & TCS_BOTTOM ? strip.top : strip.bottom;
        }
        InflateRect(&rect, -1, -1);  // 四边留给插件画的边框
    } else {
        TabCtrl_AdjustRect(tab, FALSE, &rect);
        --rect.bottom;
    }
    SetWindowPos(page_->window(), HWND_TOP, rect.left, rect.top, std::max(rect.right - rect.left, 0L),
                 std::max(rect.bottom - rect.top, 0L), SWP_NOACTIVATE);
}

LRESULT CALLBACK SettingsTab::WorkBarProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam, UINT_PTR,
                                          DWORD_PTR self_param) {
    auto* const self = reinterpret_cast<SettingsTab*>(self_param);
    if (message == WM_NOTIFY && reinterpret_cast<const NMHDR*>(lparam)->code == TCN_SELCHANGE) {
        const HWND tab = reinterpret_cast<const NMHDR*>(lparam)->hwndFrom;
        if (self->retitling_) {
            return 0;  // 下面重选页签引出的通知。不能往下传，IDE 会看到我们的序号
        }
        if (self->IsSelected(tab)) {
            // 照常往下传，让别的插件收起它们盖在上面的页面，但对外说选中的是 IDE 自己的那一页。
            // 不能让 IDE 知道我们的序号：它会存进注册表，下次启动或卸载插件后，
            // 它不认识这个序号，工作夹就会是空白的。
            self->disguised_ = true;
            const LRESULT result = DefSubclassProc(window, message, wparam, lparam);
            self->disguised_ = false;
            self->ShowPage(tab);
            SetFocus(self->page_->window());
            // eide 在上面的通知里按对外说的序号取停靠栏标题，会写成 IDE 那一页的名字。
            // 它在 TCM_SETCURSEL 时也更新标题，所以重选一次当前页签；没有 eide 时什么都不变。
            self->retitling_ = true;
            TabCtrl_SetCurSel(tab, TabCtrl_GetCurSel(tab));
            self->retitling_ = false;
            return result;
        }
        self->Update(tab);
    }
    return DefSubclassProc(window, message, wparam, lparam);
}

LRESULT CALLBACK SettingsTab::TabProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam, UINT_PTR,
                                      DWORD_PTR self_param) {
    auto* const self = reinterpret_cast<SettingsTab*>(self_param);
    if (message == TCM_GETCURSEL && self->disguised_) {
        return self->ide_page_;
    }
    if (message == WM_GETFONT && self->creating_page_) {
        // 设置页照抄页签控件的字体。eide 把页签放在左右两边时给控件换的是竖排字体，照抄过来文字看不见。
        const LRESULT font = DefSubclassProc(window, message, wparam, lparam);
        if (!self->upright_font_) {
            self->upright_font_ = CreateUprightFont(reinterpret_cast<HFONT>(font));
        }
        return self->upright_font_ ? reinterpret_cast<LRESULT>(self->upright_font_) : font;
    }
    if (message == TCM_INSERTITEMA || message == TCM_INSERTITEMW) {
        // 别的插件会记住自己页签的序号。让它们插在我们前面，我们始终排在最后，
        // 这样移除我们的页签时，它们的序号不变。
        wparam = std::min(wparam, static_cast<WPARAM>(self->Index(window)));
    }
    const LRESULT result = DefSubclassProc(window, message, wparam, lparam);
    switch (message) {
        case TCM_SETCURSEL:  // IDE 自己切页时不发通知，例如在窗口设计器里点组件会切到“属性”
            if (window == self->ActiveTab()) {
                self->Update(window);
            }
            break;
        case WM_SHOWWINDOW:  // 停靠方向变化时，IDE 改用另一个页签控件
            if (wparam) {
                self->Update(window);
            }
            break;
        case WM_SIZE:
            if (self->page_ && GetParent(self->page_->window()) == window) {
                self->PlacePage(window);
            }
            break;
    }
    return result;
}
