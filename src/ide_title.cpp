#include "ide_title.h"

#include <cwctype>

namespace {

bool IsAbsolutePath(std::wstring_view text) {
    return text.starts_with(L"\\\\") ||
           (text.size() >= 3 && std::iswalpha(text[0]) && text[1] == L':' && text[2] == L'\\');
}

}  // namespace

std::optional<std::wstring> ParseProjectPath(const std::wstring& title,
                                             const std::function<bool(const std::wstring&)>& file_exists) {
    constexpr std::wstring_view kSeparator = L" - ";
    size_t start = title.find(kSeparator);
    while (start != std::wstring::npos && !IsAbsolutePath(std::wstring_view(title).substr(start + kSeparator.size()))) {
        start = title.find(kSeparator, start + 1);
    }
    if (start == std::wstring::npos) {
        return std::nullopt;
    }
    start += kSeparator.size();

    // 从最长的候选开始试。
    for (size_t end = title.rfind(L" ["); end != std::wstring::npos && end > start; end = title.rfind(L" [", end - 1)) {
        std::wstring path = title.substr(start, end - start);
        if (file_exists(path)) {
            return path;
        }
    }
    return std::nullopt;
}
