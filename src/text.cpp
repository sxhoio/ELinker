#include "text.h"

#include <windows.h>

namespace {

std::string Encode(UINT code_page, std::wstring_view text) {
    const int length = static_cast<int>(text.size());
    const int size = WideCharToMultiByte(code_page, 0, text.data(), length, nullptr, 0, nullptr, nullptr);
    std::string result(static_cast<size_t>(size), '\0');
    WideCharToMultiByte(code_page, 0, text.data(), length, result.data(), size, nullptr, nullptr);
    return result;
}

}  // namespace

std::string ToGbk(std::wstring_view text) {
    return Encode(936, text);
}

std::string ToUtf8(std::wstring_view text) {
    return Encode(CP_UTF8, text);
}

std::wstring FromUtf8(std::string_view text) {
    const int length = static_cast<int>(text.size());
    const int size = MultiByteToWideChar(CP_UTF8, 0, text.data(), length, nullptr, 0);
    std::wstring result(static_cast<size_t>(size), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), length, result.data(), size);
    return result;
}
