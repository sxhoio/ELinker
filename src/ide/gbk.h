#pragma once

#include <optional>
#include <string>
#include <string_view>

// IDE 里的 GBK 文本和 UTF-8 互转，不丢任何字节。可以在任意线程调用。
//
// 代码页 936 的每个合法字符（含自定义区）都和 Unicode 一一对应，能原样转回。
// 源码里偶尔有不合法的字节，例如被截断的半个汉字，系统转换会把它们变成问号。
// 这里把这样的字节 0xNN 记成私用区字符 U+F7NN：936 不使用这一段，所以同样能认出来并还原。
std::string GbkToUtf8(std::string_view gbk);

// 有字符不能用 GBK 表示时返回空，并在 bad 里给出第一个这样的字符。
std::optional<std::string> Utf8ToGbk(std::string_view utf8, std::string& bad);
