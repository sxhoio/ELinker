#pragma once

#include <epl_sdk.h>

#include <optional>
#include <string>

// 对官方支持库接口和 IDE 窗口的封装。除 SetNotify 外，都只能在 IDE 主线程调用。
namespace ide {

// 记下 IDE 提供的回调。IDE 可能多次通知，以最后一次为准。
void SetNotify(PFN_NOTIFY_SYS notify);

HWND MainWindow();
// 执行 IDE 的一项官方功能（NES_RUN_FUNC），返回 IDE 有没有处理。
bool RunFunction(DWORD function, void* param1, void* param2);
std::wstring WindowTitle(HWND window);

struct Page {
    int type;  // FN_GET_ACTIVE_WND_TYPE 的返回值，0 表示 IDE 没有给出类型
    std::wstring title;
    std::optional<int> caret_row;
    std::optional<int> caret_col;
};

// 当前活动的页面；没有打开任何页面时返回空。
std::optional<Page> CurrentPage();

// 左侧工作夹的内容窗口，“支持库”“程序”“属性”页签都在里面。找不到时返回空。
HWND FindWorkBar();
// 可以在任何线程调用。
bool IsWorkBar(HWND window);
// 显示或隐藏左侧工作夹，等同于 IDE 的“工作夹”开关。
void ToggleWorkBar();

// 工作夹里的两个页签控件。工作夹停靠在上下方向时 IDE 会改用第二个，两个的页签要保持一致。
inline constexpr int kWorkBarTabIds[] = {1000, 1002};
// IDE 自己的页签个数：“支持库”“程序”“属性”，总在最前面。
inline constexpr int kWorkBarPageCount = 3;
// “支持库”树和“程序”树的编号，它们是当前那个页签控件的子窗口。
inline constexpr int kWorkBarTreeIds[] = {1022, 1019};

}  // namespace ide
