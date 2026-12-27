#pragma once

#include <windows.h>

#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "app_data.h"
#include "background.h"
#include "mcp_service.h"
#include "theme.h"
#include "updater.h"

// 设置页面：上面是菜单列表，下面显示选中那一项的内容。
// 只在页面看得见时更新，全部由事件触发，没有定时器。
// 所有函数都必须在 IDE 主线程调用。
class SettingsPage {
public:
    SettingsPage(HWND parent, HWND ide_window, McpService& service, Background& background, Updater& updater);
    ~SettingsPage();
    SettingsPage(const SettingsPage&) = delete;
    SettingsPage& operator=(const SettingsPage&) = delete;

    HWND window() const { return window_; }
    // 从菜单打开：回到第一项，并取得焦点。
    void Open();

private:
    // 菜单里的一项。新增一项：在这里加一个值，写它的 Create 函数和 Layout 分支。
    enum Section { kStatus, kAccess, kAbout, kSectionCount };

    // 要读磁盘才知道的内容，由后台线程填写。
    struct Facts {
        std::mutex mutex;
        std::wstring project;  // 空表示没有工程或无法确定
        bool checked = false;  // 入口核对过了
        std::wstring ide_problem;  // 停用的原因，空表示能用
        bool allow_save = false;  // 磁盘上的设置，别的 IDE 也会改
        bool allow_run = false;  // 同上
    };

    HWND Add(Section section, const wchar_t* class_name, const wchar_t* text, DWORD style, DWORD ex_style = 0);
    HWND AddText(Section section, const wchar_t* text, DWORD style = 0);
    HWND AddLink(Section section, const wchar_t* text);
    bool IsLink(HWND control) const { return control == home_ || control == releases_ || control == copy_problem_; }
    void CreateStatus();
    void CreateAccess();
    void CreateAbout();

    void Select(Section section);
    void Layout();
    void LayoutStatus(int y);
    void LayoutAccess(int y);
    void LayoutAbout(int y);
    void Move(HWND control, int x, int y, int width, int height) const;
    int PlaceText(HWND control, int x, int y, int width) const;
    int PlaceRow(HWND label, HWND value, int y, int label_width) const;
    int PlaceCheckBox(HWND control, int y) const;
    int TextWidth(const wchar_t* text) const;
    int Scale(int pixels) const;

    void Refresh();
    void RefreshStatus();
    void RefreshAccess();
    void RefreshAbout();
    void RefreshMenu() const;
    void RequestFacts();
    void SetText(HWND control, const std::wstring& text) const;
    void OnShow(bool shown);
    void OnToggleAllow();
    void OnToggleAllowSave();
    void OnToggleAllowRun();
    void OnToggleAutoCheck();
    void OnUpdateButton();
    void OnCopy(HWND source, HWND note);
    void OpenInShell(const wchar_t* url);
    void ApplyTheme();
    void DrawMenuItem(const DRAWITEMSTRUCT& item) const;
    void DrawLink(const DRAWITEMSTRUCT& item) const;
    LRESULT OnColor(HDC dc, HWND control) const;
    LRESULT OnMessage(UINT message, WPARAM wparam, LPARAM lparam);

    static LRESULT CALLBACK PageProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam);
    static LRESULT CALLBACK ControlProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam, UINT_PTR, DWORD_PTR);
    static LRESULT CALLBACK IdeWindowProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam, UINT_PTR, DWORD_PTR);

    const HWND ide_window_;
    McpService& service_;
    Background& background_;
    Updater& updater_;
    Theme theme_;  // eide 的配色；控件销毁在先，它销毁在后
    const std::shared_ptr<Facts> facts_ = std::make_shared<Facts>();
    const Config config_;  // 打开页面时的设置，只用来决定复选框一开始的样子

    HWND window_ = nullptr;
    HFONT font_ = nullptr;  // 旁边页签的字体，不归我们释放
    HFONT link_font_ = nullptr;  // 同样的字体加下划线
    int line_height_ = 0;
    int width_ = 0;
    int height_ = 0;
    int label_width_ = 0;
    bool stale_ = false;  // 看不见期间有变化，下次重画时要更新
    mutable bool moved_ = false;  // 这次布局里有控件动过
    Section section_ = kStatus;
    std::vector<HWND> controls_[kSectionCount];

    HWND menu_ = nullptr;
    // 状态
    HWND service_label_ = nullptr, service_text_ = nullptr;
    HWND address_label_ = nullptr, address_text_ = nullptr;
    HWND port_note_ = nullptr;
    HWND version_label_ = nullptr, version_text_ = nullptr;
    HWND copy_problem_ = nullptr;  // 只在停用时显示
    HWND project_label_ = nullptr, project_text_ = nullptr;
    HWND client_label_ = nullptr, client_text_ = nullptr;
    HWND line_ = nullptr;
    HWND allow_ = nullptr;
    HWND allow_save_ = nullptr;
    HWND allow_run_ = nullptr;
    HWND tooltip_ = nullptr;
    // 接入
    HWND tool_label_ = nullptr, tool_ = nullptr;
    HWND hint_ = nullptr;
    HWND command_ = nullptr;
    HWND copy_ = nullptr;
    HWND copied_ = nullptr;
    // 关于
    HWND version_ = nullptr;
    HWND home_label_ = nullptr, home_ = nullptr;
    HWND update_label_ = nullptr, update_text_ = nullptr;
    HWND releases_ = nullptr;  // 只在更新失败时显示
    HWND update_ = nullptr;
    bool update_had_focus_ = false;  // 禁用它时焦点在它上面，恢复时要还给它
    HWND auto_check_ = nullptr;
    HWND components_label_ = nullptr;
    HWND components_ = nullptr;
    HWND open_logs_ = nullptr;
};
