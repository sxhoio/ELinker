#pragma once

#include <optional>
#include <string>

// 关于 IDE 本身和当前工程的信息。这里的函数会读磁盘，不要在 IDE 主线程调用。

std::wstring IdePath();
// 主程序文件的 SHA-256，小写。第一次用到时计算，之后直接返回。
const std::string& IdeSha256();
// 是不是我们核对过的版本（易语言 5.95）。
bool IdeSupported();
// 由主窗口标题得到当前工程的路径，见 ide_title.h。
std::optional<std::wstring> ProjectPath(const std::wstring& window_title);
