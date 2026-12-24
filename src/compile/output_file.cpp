#include "compile/output_file.h"

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <optional>
#include <string_view>

#include "compile/error.h"
#include "file_id.h"
#include "ide/project.h"
#include "text.h"

namespace compile {
namespace {

class File {
public:
    File(const std::wstring& path, DWORD access)
        : handle_(CreateFileW(path.c_str(), access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                              OPEN_EXISTING, 0, nullptr)) {}
    ~File() {
        if (valid()) {
            CloseHandle(handle_);
        }
    }
    File(const File&) = delete;
    File& operator=(const File&) = delete;

    bool valid() const { return handle_ != INVALID_HANDLE_VALUE; }
    std::uint64_t size() const {
        LARGE_INTEGER size{};
        GetFileSizeEx(handle_, &size);
        return static_cast<std::uint64_t>(size.QuadPart);
    }
    bool Read(void* data, DWORD bytes) {
        DWORD read = 0;
        return ReadFile(handle_, data, bytes, &read, nullptr) && read == bytes;
    }

private:
    const HANDLE handle_;
};

const wchar_t* Extension(Target target) {
    return target == Target::kWinDll ? L".dll" : target == Target::kEcom ? L".ec" : L".exe";
}

// 易语言用 ANSI 接口打开文件，路径要转成系统代码页。有字符转不了时返回空。
std::optional<std::string> ToAnsi(const std::wstring& text) {
    const int length = static_cast<int>(text.size());
    std::string ansi(text.size() * 4, '\0');
    ansi.resize(static_cast<std::size_t>(WideCharToMultiByte(CP_ACP, 0, text.data(), length, ansi.data(),
                                                             static_cast<int>(ansi.size()), nullptr, nullptr)));
    std::wstring back(ansi.size(), L'\0');
    back.resize(static_cast<std::size_t>(MultiByteToWideChar(CP_ACP, 0, ansi.data(), static_cast<int>(ansi.size()),
                                                             back.data(), static_cast<int>(back.size()))));
    return back == text ? std::optional(ansi) : std::nullopt;
}

// 错误码换成能指导下一步的说明。
std::string Reason(DWORD error) {
    switch (error) {
        case ERROR_SHARING_VIOLATION:
        case ERROR_LOCK_VIOLATION:
        case ERROR_USER_MAPPED_FILE:
            return "正被其他程序占用，可能它正在运行";
        case ERROR_ACCESS_DENIED:
            return "不能写入，可能它正在运行、被其他程序占用，或者没有权限";
        case ERROR_DISK_FULL:
            return "磁盘空间不足";
        default:
            return "Windows 错误码 " + std::to_string(error);
    }
}

// PE 文件头正确、类型相符、每个节的数据都在文件里。不对就返回说明。
std::string CheckPe(File& file, Target target) {
    const std::uint64_t size = file.size();
    BYTE head[4096];
    const DWORD bytes = static_cast<DWORD>(std::min<std::uint64_t>(size, sizeof(head)));
    IMAGE_DOS_HEADER dos;
    if (bytes < sizeof(dos) || !file.Read(head, bytes)) {
        return "文件不完整";
    }
    std::memcpy(&dos, head, sizeof(dos));
    IMAGE_NT_HEADERS32 nt;
    if (dos.e_magic != IMAGE_DOS_SIGNATURE || dos.e_lfanew < 0 || dos.e_lfanew + sizeof(nt) > bytes) {
        return "不是可执行文件";
    }
    std::memcpy(&nt, head + dos.e_lfanew, sizeof(nt));
    if (nt.Signature != IMAGE_NT_SIGNATURE || nt.FileHeader.Machine != IMAGE_FILE_MACHINE_I386 ||
        !(nt.FileHeader.Characteristics & IMAGE_FILE_EXECUTABLE_IMAGE)) {
        return "不是 32 位可执行文件";
    }
    const bool is_dll = (nt.FileHeader.Characteristics & IMAGE_FILE_DLL) != 0;
    const bool is_console = nt.OptionalHeader.Subsystem == IMAGE_SUBSYSTEM_WINDOWS_CUI;
    if (is_dll != (target == Target::kWinDll) || (!is_dll && is_console != (target == Target::kWinConsoleExe))) {
        return "文件类型和要求的不同";
    }
    const std::size_t sections = dos.e_lfanew + offsetof(IMAGE_NT_HEADERS32, OptionalHeader) +
                                 nt.FileHeader.SizeOfOptionalHeader;
    if (nt.FileHeader.NumberOfSections == 0 ||
        sections + nt.FileHeader.NumberOfSections * sizeof(IMAGE_SECTION_HEADER) > bytes) {
        return "文件头不完整";
    }
    for (WORD i = 0; i < nt.FileHeader.NumberOfSections; ++i) {
        IMAGE_SECTION_HEADER section;
        std::memcpy(&section, head + sections + i * sizeof(section), sizeof(section));
        if (std::uint64_t{section.PointerToRawData} + section.SizeOfRawData > size) {
            return "文件不完整";
        }
    }
    return {};
}

// 易模块和源程序是同一种格式，靠第一段里的文件类型和工程类型区分。设了密码的只有开头的标记能核对。
std::string CheckEcom(File& file) {
    const auto size = static_cast<DWORD>(file.size());
    constexpr std::string_view kEncrypted = "WTLE";
    const HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, size);
    void* data = memory ? GlobalLock(memory) : nullptr;
    if (!data || size <= kEncrypted.size() || !file.Read(data, size)) {
        GlobalFree(memory);
        return "文件不完整";
    }
    const bool encrypted = std::memcmp(data, kEncrypted.data(), kEncrypted.size()) == 0;
    GlobalUnlock(memory);
    if (encrypted) {
        GlobalFree(memory);
        return {};
    }
    try {
        const project::Image image(memory);  // 接管 memory
        std::uint32_t kind[3];                // 文件类型（3 是易模块）、保留、工程类型（1000 是易模块）
        constexpr std::size_t kKind = 8 + 8 + 0x5C + 0x10;
        if (image.bytes().size() > kKind + sizeof(kind)) {
            std::memcpy(kind, image.bytes().data() + kKind, sizeof(kind));
            if (kind[0] == 3 && kind[2] == 1000) {
                return {};
            }
        }
    } catch (const project::Error&) {
    }
    return "不是完整的易模块";
}

// 用目录的标识和文件名给互斥体命名：同一个文件不管路径怎么写，名字都一样。已经被别人占住时返回 false。
// 只看名字在不在，不等待，也不要求拥有它。
bool Claim(const std::filesystem::path& path, HANDLE& claim) {
    std::wstring name;
    if (const auto directory = GetFileId(path.parent_path().wstring())) {
        wchar_t id[32];
        swprintf_s(id, L"%08lx-%016llx-", directory->volume, directory->index);
        name = id + path.filename().wstring();
    } else {
        name = path.generic_wstring();  // 没有标识，只比路径。名字里不能有反斜杠
    }
    CharLowerW(name.data());
    claim = CreateMutexW(nullptr, FALSE, (L"Local\\ELinker-" + name).c_str());
    const DWORD error = GetLastError();
    return error != ERROR_ALREADY_EXISTS && error != ERROR_ACCESS_DENIED;
}

}  // namespace

OutputFile::OutputFile(const std::wstring& path, Target target) : target_(target) {
    const std::filesystem::path requested(path);
    if (!requested.is_absolute()) {
        throw Error("output_path 要写完整路径，例如 D:\\输出\\程序.exe");
    }
    std::filesystem::path final_path = requested.lexically_normal().make_preferred();
    if (!final_path.has_filename() || final_path.filename().wstring().find_first_of(L"<>:\"|?*") != std::wstring::npos) {
        throw Error("output_path 里没有文件名，或者文件名不合法：" + ToUtf8(path));
    }
    std::wstring extension = final_path.extension().wstring();
    if (extension.empty()) {
        final_path += Extension(target);
    } else {
        CharLowerW(extension.data());
        const bool known = extension == L".exe" || extension == L".dll" || extension == L".ec";
        if (extension == L".e" || (known && extension != Extension(target))) {
            // 多半是弄错了工程类型；.e 则会盖掉源程序。
            throw Error("output_path 的扩展名应该是 " + ToUtf8(Extension(target)) + "，实际是 " + ToUtf8(extension));
        }
    }
    path_ = final_path.wstring();

    const std::wstring parent = final_path.parent_path().wstring();
    const DWORD attributes = GetFileAttributesW(parent.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES || !(attributes & FILE_ATTRIBUTE_DIRECTORY)) {
        throw Error("输出目录不存在，请先建好：" + ToUtf8(parent));
    }
    std::error_code ignored;
    if (std::filesystem::is_directory(final_path, ignored)) {
        throw Error("output_path 是一个已有的目录：" + ToUtf8(path_));
    }
    HANDLE claim = nullptr;
    const bool claimed = Claim(final_path, claim);
    claim_.reset(claim);
    if (!claimed) {
        throw Error("没有开始编译：另一个易语言正在编译到同一个文件。请等它完成，或者换一个 output_path。" + ToUtf8(path_));
    }
    if (GetFileAttributesW(path_.c_str()) != INVALID_FILE_ATTRIBUTES) {
        // 先试一下能不能替换，免得编译几分钟之后才发现。
        if (!File(path_, GENERIC_WRITE | DELETE).valid()) {
            const DWORD error = GetLastError();
            throw Error("没有开始编译：输出文件" + Reason(error) + "。" + ToUtf8(path_));
        }
    }

    directory_ = (final_path.parent_path() / (L"~elinker." + std::to_wstring(GetCurrentProcessId()))).wstring();
    temporary_ = (std::filesystem::path(directory_) / final_path.filename()).wstring();
    const std::optional<std::string> ansi = ToAnsi(temporary_);
    if (!ansi) {
        throw Error("output_path 里有系统代码页（中文系统是 GBK）不能表示的字符，易语言不支持：" + ToUtf8(path_));
    }
    temporary_ansi_ = *ansi;
    if (temporary_ansi_.size() >= MAX_PATH) {
        throw Error("output_path 太长，易语言最多支持 " + std::to_string(MAX_PATH - 1) + " 个字节，请换一个短一些的目录");
    }
    std::filesystem::remove_all(directory_, ignored);  // 同一进程号的 IDE 以前崩溃时可能留下
    if (!CreateDirectoryW(directory_.c_str(), nullptr)) {
        const DWORD error = GetLastError();
        throw Error("不能写入输出目录：" + Reason(error) + "。" + ToUtf8(parent));
    }
    SetFileAttributesW(directory_.c_str(), FILE_ATTRIBUTE_HIDDEN);
}

OutputFile::~OutputFile() {
    std::error_code ignored;
    std::filesystem::remove_all(directory_, ignored);
}

std::uint64_t OutputFile::Commit() {
    std::uint64_t size = 0;
    {
        File file(temporary_, GENERIC_READ);
        if (!file.valid()) {
            throw Error("IDE 没有生成输出文件");
        }
        size = file.size();
        const std::string problem = target_ == Target::kEcom ? CheckEcom(file) : CheckPe(file, target_);
        if (!problem.empty()) {
            throw Error("IDE 生成的文件无效：" + problem);
        }
    }
    if (!MoveFileExW(temporary_.c_str(), path_.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        const DWORD error = GetLastError();
        throw Error("编译成功，但不能替换输出文件：" + Reason(error) + "。原有的文件没有改动。" + ToUtf8(path_));
    }
    return size;
}

}  // namespace compile
