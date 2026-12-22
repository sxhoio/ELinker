#include "ide_info.h"

#include <windows.h>
#include <bcrypt.h>

#include <stdexcept>
#include <vector>

#include "ide_title.h"

namespace {

constexpr char kSupportedIde[] = "368cbbd323d2c5bc00f0c072b116333f75339fc0742e238d3e5e6ff17abe1409";

std::vector<unsigned char> ReadFileBytes(const std::wstring& path) {
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return {};
    }
    std::vector<unsigned char> data(GetFileSize(file, nullptr));
    DWORD read = 0;
    ReadFile(file, data.data(), static_cast<DWORD>(data.size()), &read, nullptr);
    CloseHandle(file);
    data.resize(read);
    return data;
}

std::string Sha256(const std::wstring& path) {
    std::vector<unsigned char> data = ReadFileBytes(path);
    unsigned char hash[32];
    if (data.empty() || BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, data.data(), static_cast<ULONG>(data.size()),
                                   hash, sizeof(hash)) != 0) {
        throw std::runtime_error("cannot hash the IDE executable");
    }
    std::string text;
    for (const unsigned char byte : hash) {
        constexpr char kDigits[] = "0123456789abcdef";
        text += kDigits[byte >> 4];
        text += kDigits[byte & 15];
    }
    return text;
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
