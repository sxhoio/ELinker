#include "compile/linker.h"

#include <cwchar>
#include <filesystem>

#include "ide/gbk.h"
#include "text.h"

namespace compile {

bool IsLinker(std::string_view command, std::string_view output) {
    return command.find("/out:\"" + std::string(output) + '"') != std::string_view::npos;
}

std::wstring LinkerEnvironment(std::string_view output) {
    const std::wstring directory = std::filesystem::path(FromUtf8(GbkToUtf8(output))).parent_path().wstring();
    constexpr std::size_t kLongest = 247;  // 实测。再长一个字节，VC6 的链接器就报 cannot open file "TEMPFILE"
    if (ToGbk(directory).size() > kLongest) {
        return {};
    }
    std::wstring block;
    wchar_t* const variables = GetEnvironmentStringsW();
    for (const wchar_t* each = variables; each && *each; each += std::wcslen(each) + 1) {
        if (_wcsnicmp(each, L"TEMP=", 5) != 0 && _wcsnicmp(each, L"TMP=", 4) != 0) {
            block.append(each, std::wcslen(each) + 1);
        }
    }
    FreeEnvironmentStringsW(variables);
    for (const wchar_t* name : {L"TEMP=", L"TMP="}) {
        block += name + directory + L'\0';
    }
    return block;  // 末尾的空字符由 std::wstring 自带
}

HeldLibraries::~HeldLibraries() {
    for (const HANDLE file : files_) {
        CloseHandle(file);
    }
}

void HeldLibraries::Hold(std::string_view command) {
    const ULONGLONG deadline = GetTickCount64() + 2000;
    // 静态库各自放在一对引号里，前面是空格；/LIBPATH:"…" 和 /out:"…" 不是。
    for (std::size_t begin = 0; (begin = command.find('"', begin)) != std::string_view::npos;) {
        const std::size_t end = command.find('"', begin + 1);
        if (end == std::string_view::npos) {
            return;
        }
        const std::wstring path = FromUtf8(GbkToUtf8(command.substr(begin + 1, end - begin - 1)));
        const bool separate = begin > 0 && command[begin - 1] == ' ';
        begin = end + 1;
        if (!separate || path.size() < 4 || _wcsicmp(path.c_str() + path.size() - 4, L".lib") != 0) {
            continue;
        }
        HANDLE file;
        while ((file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr)) ==
                   INVALID_HANDLE_VALUE &&
               GetLastError() == ERROR_SHARING_VIOLATION && GetTickCount64() < deadline) {
            Sleep(1);
        }
        if (file != INVALID_HANDLE_VALUE) {
            files_.push_back(file);
        }
    }
}

}  // namespace compile
