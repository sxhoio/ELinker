#pragma once

#include <windows.h>

#include <string>
#include <string_view>

namespace compile {

struct Answer {
    int button;         // 消息框的返回值，例如 IDNO
    const char* label;  // 给调用者看的说明，UTF-8
    bool certain;       // false 表示拿不准这个提示框的含义，编译结果要当作失败
};

// 编译期间出现的消息框该怎么答。text 是 GBK 原文，type 是 MessageBox 的 uType，elapsed_ms 是编译已经用掉的时间，
// dialog_ms 是链接器或链接后动作自己开着对话框、等人处理的时间，没有对话框时为 0。
Answer Decide(std::string_view text, UINT type, ULONGLONG elapsed_ms, ULONGLONG dialog_ms = 0);

// 对话框的标题和里面的文字，一行一个。
std::wstring DialogText(HWND dialog);

// since（系统时间）以后由本进程启动的程序里，正开着看得见的对话框的那一个：第一行是程序名，后面是对话框的文字。
// 没有时返回空。更早启动的不算：那是用户从 IDE 里打开的工具，和编译无关。
std::wstring ChildDialog(const FILETIME& since);

}  // namespace compile
