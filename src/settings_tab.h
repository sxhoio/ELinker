#pragma once

#include <windows.h>
#include <commctrl.h>

#include <memory>

#include "background.h"
#include "mcp_service.h"
#include "settings_page.h"
#include "updater.h"

// 左侧工作夹里的“ELinker”页签：负责插入页签、和 IDE 自己的页面来回切换。
// 官方的 FN_ADD_TAB 只能加到底部的状态夹，所以这里直接操作页签控件。
// 所有函数都必须在 IDE 主线程调用。
class SettingsTab {
public:
    // work_bar 是左侧工作夹的内容窗口；为空时没有页签，其余照常。
    SettingsTab(HWND ide_window, HWND work_bar, McpService& service, Background& background, Updater& updater);
    // 移除页签，恢复成没有插件的样子。
    ~SettingsTab();
    SettingsTab(const SettingsTab&) = delete;
    SettingsTab& operator=(const SettingsTab&) = delete;

    // 切到这个页签；工作夹被隐藏时先显示它。
    void Open();

private:
    void Insert(HWND tab);
    void Remove(HWND tab);
    int Index(HWND tab) const;
    void NotifySelected(HWND tab) const;
    bool IsSelected(HWND tab) const;
    HWND ActiveTab() const;
    void RearrangeWorkBar() const;
    void Update(HWND tab);  // 按选中的页签显示或隐藏我们的页面
    void ShowPage(HWND tab);
    void HidePage();
    void PlacePage(HWND tab) const;

    static LRESULT CALLBACK WorkBarProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam, UINT_PTR, DWORD_PTR self);
    static LRESULT CALLBACK TabProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam, UINT_PTR, DWORD_PTR self);

    const HWND ide_window_;
    McpService& service_;
    Background& background_;
    Updater& updater_;
    const HWND work_bar_;
    int ide_page_ = 0;        // IDE 自己的页面里，最近显示的是第几个
    bool disguised_ = false;  // 正在告诉别人“选中的是 ide_page_”，见 WorkBarProc
    bool retitling_ = false;  // 正在重选自己的页签让 eide 更新标题，见 WorkBarProc
    bool creating_page_ = false;    // 正在创建设置页，这时页签控件要报横排字体
    HFONT upright_font_ = nullptr;  // 页签控件的字体是竖排时，给设置页用的横排副本
    std::unique_ptr<SettingsPage> page_;  // 第一次打开时才创建
};
