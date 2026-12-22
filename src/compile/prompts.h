#pragma once

#include <windows.h>

#include <string_view>

namespace compile {

struct Answer {
    int button;         // 消息框的返回值，例如 IDNO
    const char* label;  // 给调用者看的说明，UTF-8
    bool certain;       // false 表示拿不准这个提示框的含义，编译结果要当作失败
};

// 编译期间出现的消息框该怎么答。text 是 GBK 原文，type 是 MessageBox 的 uType，elapsed_ms 是编译已经用掉的时间。
Answer Decide(std::string_view text, UINT type, ULONGLONG elapsed_ms);

}  // namespace compile
