#pragma once

#include <windows.h>

#include <optional>
#include <string>
#include <utility>
#include <vector>

// 让设置页跟随 eide（易IDE视觉库）当前的配色。没装 eide、读不到或配色文件异常时 colors() 为空，
// 这时本类什么都不画，控件保持系统原样。只读 eide 的两个配置文件，不调用、不挂钩它。
// 所有函数都必须在 IDE 主线程调用。
struct Palette {
    COLORREF back;         // 页面底色
    COLORREF text;
    COLORREF dim;          // 次要的文字
    COLORREF disabled;     // 禁用的文字
    COLORREF field;        // 列表、输入框的底色
    COLORREF border;       // 列表、输入框的边框
    COLORREF outline;      // 按钮、复选框的边框，比上面的明显
    COLORREF button;
    COLORREF hot;          // 鼠标停在上面
    COLORREF pressed;
    COLORREF accent;       // 选中项、打钩的复选框
    COLORREF accent_text;
    COLORREF link;
    COLORREF ok;           // “运行中”这类绿色文字
    bool dark;             // 深色底
    bool operator==(const Palette&) const = default;
};

class Theme {
public:
    enum Kind : UINT_PTR { kCheckBox = 1, kButton, kCombo, kMenu, kEdit, kList, kHeader, kLine, kTooltip };

    Theme() = default;
    ~Theme();
    Theme(const Theme&) = delete;
    Theme& operator=(const Theme&) = delete;

    // 接管一个控件的绘制。控件要比本对象先销毁。
    void Add(HWND control, Kind kind);
    // 重新读取配色，返回和原来是否不同。
    bool Load();
    // 配色文件在上次读取之后有没有被改过。只看修改时间。
    bool Changed() const;
    // 把当前配色设给控件。重画由调用者做。
    void Apply();

    const Palette* colors() const { return palette_ ? &*palette_ : nullptr; }
    // 返回给 WM_CTLCOLOR* 的画刷，只在 colors() 不为空时用。
    HBRUSH back_brush() const { return back_brush_; }
    HBRUSH field_brush() const { return field_brush_; }
    // 鼠标停在菜单的第几项上，没有时是 -1。
    int hot_item() const { return hot_item_; }

    static void Fill(HDC dc, const RECT& rect, COLORREF color);
    static void Frame(HDC dc, const RECT& rect, COLORREF color);
    // 焦点框。异或绘制，深色和浅色底上都看得见。
    static void Focus(HDC dc, const RECT& rect);

private:
    void DrawCheckBox(HWND window, HDC dc) const;
    void DrawButton(HWND window, HDC dc) const;
    void DrawCombo(HWND window, HDC dc) const;
    void DrawHeader(HWND window, HDC dc) const;
    void DrawEdge(HWND window, HDC dc) const;
    void DrawLine(HWND window, HDC dc) const;
    void Draw(HWND window, Kind kind, HDC dc) const;
    void Hover(HWND window);
    void Leave(HWND window);
    LRESULT OnMessage(HWND window, Kind kind, UINT message, WPARAM wparam, LPARAM lparam);
    static LRESULT CALLBACK ControlProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam, UINT_PTR kind,
                                        DWORD_PTR self);

    std::optional<Palette> palette_;
    std::wstring config_file_, color_file_;  // 读过的两个文件，没装 eide 时为空
    FILETIME config_time_{}, color_time_{};
    std::vector<std::pair<HWND, Kind>> controls_;
    bool applied_ = false;  // 改过控件自带的颜色设置，配色失效时要改回去
    HBRUSH back_brush_ = nullptr;
    HBRUSH field_brush_ = nullptr;
    HWND hot_ = nullptr;
    int hot_item_ = -1;
};
