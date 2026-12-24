#include "file_id.h"

namespace {

// 打开着的文件。没有关闭之前，系统不会把它的编号给别的文件。
class OpenedFile {
public:
    explicit OpenedFile(const std::wstring& path)
        : file_(CreateFileW(path.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                            FILE_FLAG_BACKUP_SEMANTICS, nullptr)) {}  // 有这个标志才能打开目录
    ~OpenedFile() {
        if (file_ != INVALID_HANDLE_VALUE) {
            CloseHandle(file_);
        }
    }
    OpenedFile(const OpenedFile&) = delete;
    OpenedFile& operator=(const OpenedFile&) = delete;

    std::optional<FileId> id() const {
        BY_HANDLE_FILE_INFORMATION information;
        if (file_ == INVALID_HANDLE_VALUE || !GetFileInformationByHandle(file_, &information)) {
            return std::nullopt;
        }
        const ULONGLONG index = static_cast<ULONGLONG>(information.nFileIndexHigh) << 32 | information.nFileIndexLow;
        // 有的网络盘没有编号，全部填 0。
        return index != 0 ? std::optional(FileId{information.dwVolumeSerialNumber, index}) : std::nullopt;
    }

private:
    const HANDLE file_;
};

std::wstring FileName(const std::wstring& path) {
    return path.substr(path.rfind(L'\\') + 1);
}

}  // namespace

std::optional<FileId> GetFileId(const std::wstring& path) {
    return OpenedFile(path).id();
}

bool IsSameFile(const std::wstring& a, const std::wstring& b) {
    if (EqualsIgnoreCase(a, b)) {
        return true;
    }
    const std::wstring name_a = FileName(a), name_b = FileName(b);
    // 短文件名里一定有“~”。
    if (!EqualsIgnoreCase(name_a, name_b) && name_a.find(L'~') == std::wstring::npos && name_b.find(L'~') == std::wstring::npos) {
        return false;
    }
    const OpenedFile file_a(a);
    const auto id = file_a.id();
    return id && id == OpenedFile(b).id();
}

bool EqualsIgnoreCase(const std::wstring& a, const std::wstring& b) {
    return CompareStringOrdinal(a.data(), static_cast<int>(a.size()), b.data(), static_cast<int>(b.size()), TRUE) == CSTR_EQUAL;
}
