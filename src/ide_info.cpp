#include "ide_info.h"

#include <windows.h>
#include <cstdint>
#include <stdexcept>

#include "app_data.h"
#include "ide/checks.h"
#include "ide_title.h"

namespace {

std::string Sha256(const std::wstring& path) {
    const std::string data = ReadFileBytes(path, SIZE_MAX);
    if (data.empty()) {
        throw std::runtime_error("cannot hash the IDE executable");
    }
    return checks::Sha256(data);
}

}  // namespace

std::wstring IdePath() {
    std::wstring path(32768, L'\0');
    path.resize(GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size())));
    return path;
}

const std::string& IdeSha256() {
    static const std::string hash = Sha256(IdePath());
    return hash;
}

std::optional<std::wstring> ProjectPath(const std::wstring& window_title) {
    return ParseProjectPath(window_title, [](const std::wstring& path) {
        const DWORD attributes = GetFileAttributesW(path.c_str());
        return attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_DIRECTORY);
    });
}
