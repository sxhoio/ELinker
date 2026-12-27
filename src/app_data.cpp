#include "app_data.h"

#include <windows.h>

#include <algorithm>
#include <mutex>
#include <nlohmann/json.hpp>
#include <stdexcept>

#include "arguments.h"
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
    WriteFileBytes(path, ToUtf8(prefix + message + L"\r\n"), true);
}

}  // namespace

std::string ReadFileBytes(const std::wstring& path, size_t limit) {
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                    nullptr, OPEN_EXISTING, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return {};
    }
    std::string bytes;
    char buffer[4096];
    DWORD read = 0;
    while (bytes.size() < limit &&
           ReadFile(file, buffer, static_cast<DWORD>(std::min(sizeof(buffer), limit - bytes.size())), &read, nullptr) &&
           read > 0) {
        bytes.append(buffer, read);
    }
    CloseHandle(file);
    return bytes;
}

bool WriteFileBytes(const std::wstring& path, std::string_view data, bool append) {
    const HANDLE file = CreateFileW(path.c_str(), append ? FILE_APPEND_DATA : GENERIC_WRITE,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                    append ? OPEN_ALWAYS : CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return false;
    }
    DWORD written = 0;
    const BOOL ok = WriteFile(file, data.data(), static_cast<DWORD>(data.size()), &written, nullptr);
    CloseHandle(file);
    return ok != FALSE && written == data.size();
}

Config LoadConfig() {
    Config config;
    // 设置只有几百个字节。
    const auto json = ParseJson(ReadFileBytes(ConfigPath(), 4096));
    if (!json.is_object()) {
        return config;
    }
    const auto read_flag = [&](const char* name, bool& value) {
        if (const auto found = json.find(name); found != json.end() && found->is_boolean()) {
            value = found->get<bool>();
        }
    };
    read_flag("allow_connections", config.allow_connections);
    read_flag("check_updates", config.check_updates);
    read_flag("allow_save", config.allow_save);
    read_flag("allow_run", config.allow_run);
    if (const auto found = json.find("last_update_check"); found != json.end() && found->is_number_integer()) {
        config.last_update_check = found->get<long long>();
    }
    if (const auto found = json.find("latest_version"); found != json.end() && found->is_string()) {
        config.latest_version = found->get<std::string>();
    }
    return config;
}

void SaveConfig(const Config& config) {
    const nlohmann::json json = JsonObject({{"allow_connections", config.allow_connections},
                                            {"check_updates", config.check_updates},
                                            {"allow_save", config.allow_save},
                                            {"allow_run", config.allow_run},
                                            {"last_update_check", config.last_update_check},
                                            {"latest_version", config.latest_version}});
    // 写好再换上去，别的 IDE 不会读到写了一半的内容。
    const std::wstring path = ConfigPath();
    const std::wstring temporary = path + L"." + std::to_wstring(GetCurrentProcessId()) + L".tmp";
    if (!WriteFileBytes(temporary, json.dump()) ||
        !MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(temporary.c_str());
        Log(L"保存设置失败");
    }
}

void EditConfig(FunctionRef<void(Config&)> edit) {
    static std::mutex mutex;
    const std::lock_guard lock(mutex);
    Config config = LoadConfig();
    edit(config);
    SaveConfig(config);
}

std::wstring BackupFolder() {
    return DataFolder() + L"\\backup";
}

std::wstring InstallBackupFolder() {
    return DataFolder() + L"\\install-backup";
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
