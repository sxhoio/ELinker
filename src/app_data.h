#pragma once

#include <string>
#include <string_view>

// 设置和日志，都放在 %LOCALAPPDATA%\ELinker\ 下，多个 IDE 共用。

struct Config {
    bool allow_connections = true;  // 允许 AI 工具连接
};

// 读取 config.json。文件不存在或内容不对时用默认值。
Config LoadConfig();
void SaveConfig(const Config& config);

// 读写整个文件直接用这两个函数，不用 iostream：它会让 ELinker.fne 大几十 KB。
// 读文件开头的最多 limit 个字节。打不开返回空。
std::string ReadFileBytes(const std::wstring& path, size_t limit);
// 覆盖写入，append 为真时追加（多个 IDE 同时追加同一个文件也不会互相覆盖）。全部写完才返回 true。
bool WriteFileBytes(const std::wstring& path, std::string_view data, bool append = false);

// 写入代码前备份工程的文件夹。不会创建它。
std::wstring BackupFolder();

// 日志所在的文件夹，不存在时创建。
std::wstring LogFolder();

// 追加一行到 logs\ELinker.log。超过 1 MiB 就改名为 ELinker.old.log 重新开始，所以最多占 2 MiB。
// 写不进去就放弃，不影响调用方。杀毒软件可能让一次写入花上几秒，所以不要在 IDE 主线程调用。
void Log(std::wstring_view message) noexcept;
