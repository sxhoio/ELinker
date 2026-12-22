#include "ide_info.h"

#include <windows.h>
#include <cstdint>
#include <stdexcept>

#include "app_data.h"
#include "ide/checks.h"
#include "ide_title.h"

namespace {

constexpr char kSupportedIde[] = "368cbbd323d2c5bc00f0c072b116333f75339fc0742e238d3e5e6ff17abe1409";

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

bool IdeSupported() {
    return IdeSha256() == kSupportedIde;
}

std::optional<std::wstring> ProjectPath(const std::wstring& window_title) {
    return ParseProjectPath(window_title, [](const std::wstring& path) {
        const DWORD attributes = GetFileAttributesW(path.c_str());
        return attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_DIRECTORY);
    });
}
