#pragma once

#include <string>
#include <string_view>

// 项目内部一律用宽字符串；交给 IDE 的支持库信息是 GBK，JSON 和日志是 UTF-8。
std::string ToGbk(std::wstring_view text);
std::string ToUtf8(std::wstring_view text);
std::wstring FromUtf8(std::string_view text);
