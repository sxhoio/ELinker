// Workspace 的保存工程，见 workspace.h。
#include "ide/workspace.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <memory>

#include "ide/gbk.h"
#include "ide/project_save.h"
#include "text.h"

namespace fs = std::filesystem;

namespace {

using Problem = Workspace::Problem;

// 两个文件都读得出来，而且逐字节相同。
bool SameContent(const fs::path& first, const fs::path& second) {
    constexpr DWORD kBlock = 1 << 16;
    const auto open = [](const fs::path& path) {
        return CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    };
    const HANDLE files[2] = {open(first), open(second)};
    LARGE_INTEGER sizes[2]{};
    bool same = files[0] != INVALID_HANDLE_VALUE && files[1] != INVALID_HANDLE_VALUE &&
                GetFileSizeEx(files[0], &sizes[0]) && GetFileSizeEx(files[1], &sizes[1]) &&
                sizes[0].QuadPart == sizes[1].QuadPart;
    if (same) {
        const auto data = std::make_unique_for_overwrite<char[]>(2 * kBlock);
        for (long long left = sizes[0].QuadPart; same && left > 0;) {
            const DWORD want = static_cast<DWORD>(std::min<long long>(left, kBlock));
            DWORD got[2]{};
            same = ReadFile(files[0], data.get(), want, &got[0], nullptr) && got[0] == want &&
                   ReadFile(files[1], data.get() + kBlock, want, &got[1], nullptr) && got[1] == want &&
                   std::memcmp(data.get(), data.get() + kBlock, want) == 0;
            left -= want;
        }
    }
    for (const HANDLE file : files) {
        if (file != INVALID_HANDLE_VALUE) {
            CloseHandle(file);
        }
    }
    return same;
}

std::wstring FullPath(const std::wstring& path) {
    wchar_t buffer[2048];
    std::wstring full = path;
    // 把 / 换成 \，去掉 . 和 ..，再把 8.3 短名称换成长的。文件不存在时后一步不做。
    for (const auto expand : {+[](const wchar_t* in, wchar_t* out) { return GetFullPathNameW(in, 2048, out, nullptr); },
                              +[](const wchar_t* in, wchar_t* out) { return GetLongPathNameW(in, out, 2048); }}) {
        if (const DWORD length = expand(full.c_str(), buffer); length > 0 && length < 2048) {
            full.assign(buffer, length);
        }
    }
    return full;
}

bool SamePath(const std::wstring& expected, const std::wstring& actual) {
    const auto slash = [](wchar_t c) { return c == L'\\' || c == L'/'; };
    const bool absolute = expected.size() > 2 && ((expected[1] == L':' && slash(expected[2])) ||
                                                  (slash(expected[0]) && slash(expected[1])));
    return absolute && CompareStringOrdinal(FullPath(expected).c_str(), -1, FullPath(actual).c_str(), -1, TRUE) == CSTR_EQUAL;
}

// 确认旧文件能被换掉。写不了的情况要在动手以前发现：IDE 可能先把旧文件改名成 .bak。返回旧文件在不在。
bool CheckReplaceable(const std::wstring& path, const std::string& shown) {
    const DWORD attributes = GetFileAttributesW(path.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES) {
        const DWORD error = GetLastError();
        if (error == ERROR_FILE_NOT_FOUND) {
            return false;
        }
        throw Problem("找不到工程文件所在的文件夹，或者没有权限访问，没有保存（错误 " + std::to_string(error) + "）：" + shown);
    }
    if (attributes & FILE_ATTRIBUTE_READONLY) {
        throw Problem("工程文件是只读的，没有保存，文件没有变。请让用户去掉它的只读属性后再试：" + shown);
    }
    constexpr int kTries = 6;  // 杀毒、索引这类程序多半一会儿就放开
    for (int attempt = 1;; ++attempt) {
        const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        if (file != INVALID_HANDLE_VALUE) {
            CloseHandle(file);
            return true;
        }
        const DWORD error = GetLastError();
        if (error != ERROR_SHARING_VIOLATION) {
            throw Problem("工程文件写不了，可能没有权限，没有保存，文件没有变（错误 " + std::to_string(error) + "）：" + shown);
        }
        if (attempt == kTries) {
            throw Problem("工程文件正被别的程序占用，没有保存，文件没有变。请让用户关掉占用它的程序后再试：" + shown);
        }
        Sleep(200);
    }
}

// 带时区的 ISO 8601，例如 2026-12-24T03:10:22+08:00。
std::string IsoTime(const FILETIME& time) {
    SYSTEMTIME utc{}, local{};
    FILETIME shifted{};
    FileTimeToSystemTime(&time, &utc);
    SystemTimeToTzSpecificLocalTime(nullptr, &utc, &local);
    SystemTimeToFileTime(&local, &shifted);
    const auto ticks = [](const FILETIME& each) {
        return static_cast<long long>(static_cast<unsigned long long>(each.dwHighDateTime) << 32 | each.dwLowDateTime);
    };
    // SYSTEMTIME 只精确到毫秒，差值要四舍五入到分钟。
    const long long offset = ticks(shifted) - ticks(time);
    const bool west = offset < -300'000'000LL;
    const int minutes = static_cast<int>(((west ? -offset : offset) + 300'000'000LL) / 600'000'000);
    char text[48];
    std::snprintf(text, sizeof(text), "%04d-%02d-%02dT%02d:%02d:%02d%c%02d:%02d", local.wYear, local.wMonth, local.wDay,
                  local.wHour, local.wMinute, local.wSecond, west ? '-' : '+', minutes / 60, minutes % 60);
    return text;
}

}  // namespace

// 把磁盘上的旧文件原样复制到备份文件夹。最近一份已经和它相同时直接用那一份。
recovery::Backup Workspace::BackUpOldFile(const fs::path& file) {
    std::error_code ignored;
    const std::wstring name = file.stem().wstring();
    const std::wstring ending = L" " + recovery::PlainName(name) + L"（保存前）.e";
    fs::path newest;
    for (const auto& entry : fs::directory_iterator(backup_folder_, ignored)) {
        if (entry.path().filename().wstring().ends_with(ending)) {
            newest = std::max(newest, entry.path());
        }
    }
    if (recovery::Hold hold(newest); hold && SameContent(newest, file)) {
        return {newest, std::move(hold)};
    }
    recovery::Draft draft(backup_folder_);
    recovery::Backup backup;
    if (CopyFileW(file.c_str(), draft.path().c_str(), TRUE) && SameContent(draft.path(), file)) {
        backup = draft.Commit(recovery::Kind::kBeforeSave, name);
    }
    if (backup.path.empty()) {
        throw Problem("保存前要先备份磁盘上的旧文件，但备份没有写成功，所以没有保存，文件没有变。" +
                      (draft.problem().empty() ? "请检查磁盘空间" : "原因：" + draft.problem()) + "。备份文件夹：" +
                      ToUtf8(backup_folder_.wstring()));
    }
    return backup;
}

Workspace::SaveResult Workspace::Save(const std::string& expected_path) {
    const std::lock_guard lock(write_mutex_);
    RequireIdle();
    const project::SaveTarget target = main_thread_.Call(project::CheckSavable);
    SaveResult result;
    result.path = GbkToUtf8(target.path);
    const fs::path file = FromUtf8(result.path);
    if (!expected_path.empty() && !SamePath(FromUtf8(expected_path), file.wstring())) {
        throw Problem("IDE 里打开的工程和 expected_project_path 不一致，没有保存。打开的是“" + result.path + "”，要求的是“" +
                      expected_path + "”。可能连到了别的 IDE，或者用户换了工程，请先核对");
    }
    const bool existed = CheckReplaceable(file.wstring(), result.path);
    // 保存完以前一直占着这一份，还原要用它。
    const recovery::Backup old = existed ? BackUpOldFile(file) : recovery::Backup();
    const fs::path& backup = old.path;
    result.backup = ToUtf8(backup.wstring());

    // 没写成时调用：旧文件变了或者没了就还原。返回接在错误后面的说明。
    const auto restore = [&]() -> std::string {
        if (!existed) {
            // 本来就没有这个文件，只清掉写了一半的。
            if (!project::IsWholeFile(file, target.protected_by_password)) {
                DeleteFileW(file.c_str());
            }
            return {};
        }
        if (SameContent(file, backup)) {
            return "磁盘上的文件没有变";
        }
        if (CopyFileW(backup.c_str(), file.c_str(), FALSE) && SameContent(file, backup)) {
            return "磁盘上的文件已经还原成保存前的内容";
        }
        return "磁盘上的文件没能还原。请让用户先用“另存为”把工程存成另一个文件，再退出易语言。保存前的内容在这里，可以复制回去：" + result.backup;
    };
    project::SaveOutcome outcome{};
    try {
        RequireIdle();
        outcome = main_thread_.Call([&] { return project::Save(target); });
    } catch (const project::Error& error) {
        if (error.reason != project::Error::Reason::kFailed && error.reason != project::Error::Reason::kDisabled) {
            throw;  // 还没有动手
        }
        throw project::Error(error.reason, std::string(error.what()) + "。" + restore());
    }
    if (!outcome.saved || !project::IsWholeFile(file, target.protected_by_password)) {
        if (outcome.saved) {
            main_thread_.Call([] { return project::MarkModified(), true; });
        }
        throw Problem("IDE 没有把工程写成功，可能是磁盘满了、文件夹不能写，或者文件刚好被别的程序占用。没有保存，IDE 里的修改都还在。" + restore());
    }
    recovery::ProjectSaved();
    WIN32_FILE_ATTRIBUTE_DATA info{};
    GetFileAttributesExW(file.c_str(), GetFileExInfoStandard, &info);
    result.size = static_cast<unsigned long long>(info.nFileSizeHigh) << 32 | info.nFileSizeLow;
    result.mtime = IsoTime(info.ftLastWriteTime);
    result.had_changes = outcome.modified;
    if (outcome.warned) {
        result.note = "工程已经保存，但 IDE 没能照它的设置把旧文件改名成 .bak，可能原来的 .bak 是只读的或被占用";
    }
    return result;
}
