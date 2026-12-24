#pragma once

#include <windows.h>

#include <optional>
#include <string>

// 文件或目录在磁盘上的标识。同一个文件用映射盘、短文件名等不同写法打开，标识都一样。
struct FileId {
    DWORD volume;
    ULONGLONG index;
    bool operator==(const FileId&) const = default;
};

// 打不开，或者所在的磁盘给不出编号时返回空。不读内容，也不妨碍别的程序独占打开它。
std::optional<FileId> GetFileId(const std::wstring& path);

// 两个完整路径是不是同一个文件，认得映射盘、短文件名等不同写法；拿不准时算不是。
// 文件可能在连不上的网络盘上，打开要等很久，所以文件名不同就不去打开。换了文件名的硬链接因此认不出来。
bool IsSameFile(const std::wstring& a, const std::wstring& b);

bool EqualsIgnoreCase(const std::wstring& a, const std::wstring& b);
