#pragma once

#include <functional>
#include <optional>
#include <string>

// 从 IDE 主窗口标题里取出当前工程的完整路径。没有工程、没保存过或无法确定时返回空。
//
// 标题由 e.exe 按固定格式拼成（5.95 的 0x4907C0）：
//   名称[ [运行状态]][ - 完整路径 [编译条件]] - 工程类型[ - [页面标题]]
// 文件名、编译条件和页面标题里都可能有“ [”，单看文字分不清，所以用文件是否存在来确认。
std::optional<std::wstring> ParseProjectPath(const std::wstring& title,
                                             const std::function<bool(const std::wstring&)>& file_exists);
