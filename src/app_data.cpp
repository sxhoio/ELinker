#include "app_data.h"

#include <windows.h>

#include <algorithm>
#include <nlohmann/json.hpp>
#include <stdexcept>

#include "text.h"

namespace {

constexpr DWORD kMaxLogSize = 1024 * 1024;
constexpr size_t kMaxMessageLength = 1000;

// 返回 %LOCALAPPDATA%\ELinker，不存在时创建。
std::wstring DataFolder() {
    wchar_t folder[MAX_PATH];
    const DWORD length = GetEnvironmentVariableW(L"LOCALAPPDATA", folder, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) {
        throw std::runtime_error("LOCALAPPDATA is not set");
    }
    std::wstring path = std::wstring(folder) + L"\\ELinker";
    CreateDirectoryW(path.c_str(), nullptr);
    return path;
}

std::wstring ConfigPath() {
    return DataFolder() + L"\\config.json";
}

// 整个写入一次完成。append 为真时追加，多个 IDE 同时追加同一个文件也不会互相覆盖。
bool WriteText(const std::wstring& path, const std::string& text, bool append) {
    const HANDLE file = CreateFileW(path.c_str(), append ? FILE_APPEND_DATA : GENERIC_WRITE,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                    append ? OPEN_ALWAYS : CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return false;
    }
    DWORD written = 0;
    const BOOL ok = WriteFile(file, text.data(), static_cast<DWORD>(text.size()), &written, nullptr);
    CloseHandle(file);
    return ok != FALSE;
}

std::string ReadText(const std::wstring& path) {
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                    nullptr, OPEN_EXISTING, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return {};
    }
    char buffer[4096];  // 设置只有几十个字节
    DWORD read = 0;
    ReadFile(file, buffer, sizeof(buffer), &read, nullptr);
    CloseHandle(file);
    return {buffer, read};
}

void AppendLog(std::wstring message) {
    // 内容可能来自外部请求，不能让它伪造日志行或撑大文件。
    message.resize(std::min(message.size(), kMaxMessageLength));
    std::ranges::replace_if(message, [](wchar_t c) { return c < L' '; }, L' ');

    const std::wstring folder = LogFolder();
    const std::wstring path = folder + L"\\ELinker.log";
    WIN32_FILE_ATTRIBUTE_DATA info;
    if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &info) && info.nFileSizeLow > kMaxLogSize) {
        MoveFileExW(path.c_str(), (folder + L"\\ELinker.old.log").c_str(), MOVEFILE_REPLACE_EXISTING);
    }

    SYSTEMTIME now;
    GetLocalTime(&now);
    wchar_t prefix[64];
    swprintf_s(prefix, L"%04d-%02d-%02d %02d:%02d:%02d.%03d [%lu] ", now.wYear, now.wMonth, now.wDay, now.wHour,
               now.wMinute, now.wSecond, now.wMilliseconds, GetCurrentProcessId());
    WriteText(path, ToUtf8(prefix + message + L"\r\n"), true);
}

}  // namespace

Config LoadConfig() {
    Config config;
    const auto json = nlohmann::json::parse(ReadText(ConfigPath()), nullptr, false);
    const auto allow = json.is_object() ? json.find("allow_connections") : json.end();
    if (allow != json.end() && allow->is_boolean()) {
        config.allow_connections = allow->get<bool>();
    }
    return config;
}

void SaveConfig(const Config& config) {
    const nlohmann::json json = {{"allow_connections", config.allow_connections}};
    if (!WriteText(ConfigPath(), json.dump(), false)) {
        Log(L"保存设置失败");
    }
}

std::wstring BackupFolder() {
    return DataFolder() + L"\\backup";
}

std::wstring LogFolder() {
    std::wstring path = DataFolder() + L"\\logs";
    CreateDirectoryW(path.c_str(), nullptr);
    return path;
}

void Log(std::wstring_view message) noexcept {
    try {
        AppendLog(std::wstring(message));
    } catch (...) {
        // 日志写不了没有别的办法可报告。
    }
}
