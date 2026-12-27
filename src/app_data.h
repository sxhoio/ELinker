#pragma once

#include <string>
#include <string_view>

#include "function_ref.h"

// 设置和日志，都放在 %LOCALAPPDATA%\ELinker\ 下，多个 IDE 共用。

struct Config {
    bool allow_connections = true;  // 允许 AI 工具连接
    bool check_updates = true;      // 每天自动检查更新
    long long last_update_check = 0;  // 上次检查更新的时间，1970 年起的秒数
    std::string latest_version;       // 上次查到的最新版本，空表示没有查到
    bool allow_save = false;          // 允许 AI 保存工程。save_project 每次都重新读
    bool allow_run = false;           // 允许 AI 运行工程。debug 每次都重新读
};

// 读取 config.json。文件不存在或内容不对时用默认值。
Config LoadConfig();
void SaveConfig(const Config& config);
// 读出来改几项再存回去，其他项保持不变。可以在任何线程调用。
void EditConfig(FunctionRef<void(Config&)> edit);

// 读写整个文件直接用这两个函数，不用 iostream：它会让 ELinker.fne 大几十 KB。
// 读文件开头的最多 limit 个字节。打不开返回空。
std::string ReadFileBytes(const std::wstring& path, size_t limit);
// 覆盖写入，append 为真时追加（多个 IDE 同时追加同一个文件也不会互相覆盖）。全部写完才返回 true。
bool WriteFileBytes(const std::wstring& path, std::string_view data, bool append = false);

// 写入代码前备份工程的文件夹。不会创建它。
std::wstring BackupFolder();
// 替换插件前备份旧文件的文件夹，和 scripts/install.ps1 用同一个。不会创建它。
std::wstring InstallBackupFolder();

// 日志所在的文件夹，不存在时创建。
std::wstring LogFolder();

// 追加一行到 logs\ELinker.log。超过 1 MiB 就改名为 ELinker.old.log 重新开始，所以最多占 2 MiB。
// 写不进去就放弃，不影响调用方。杀毒软件可能让一次写入花上几秒，所以不要在 IDE 主线程调用。
void Log(std::wstring_view message) noexcept;
