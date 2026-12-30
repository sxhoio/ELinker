#include "ide_title.h"

#include <algorithm>
#include <cwctype>
#include <vector>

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

    // 去掉页面标题和工程类型，前面不是“]”就是没有编译条件的老版本。
    std::wstring_view body = title;
    if (body.ends_with(L']')) {
        body = body.substr(0, body.rfind(L" - ["));
    }
    body = body.substr(0, body.rfind(kSeparator));
    if (body.size() > start && !body.ends_with(L']')) {
        return std::wstring(body.substr(start));
    }

    // 从最长的候选开始。
    std::vector<std::wstring> candidates;
    size_t end = title.rfind(L"] - ");
    while (end != std::wstring::npos && (end = title.rfind(L" [", end - 1)) != std::wstring::npos && end > start) {
        candidates.push_back(title.substr(start, end - start));
    }
    if (candidates.size() == 1) {
        return candidates[0];
    }
    const auto found = std::ranges::find_if(candidates, file_exists);
    return found != candidates.end() ? std::optional(*found) : std::nullopt;
}
