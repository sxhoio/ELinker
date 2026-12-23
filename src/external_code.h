#pragma once

#include <windows.h>

#include <nlohmann/json.hpp>
#include <string>
#include <string_view>

// 用 e-packager 把一个 .e / .ec 解包成文本，给 open_external_code 用。
// e-packager 是可选的独立程序，放在 <root>\tools\，结果放在 <root>\external\。
//
// 它会加载用户装的支持库，所以一律在看不见的独立桌面上启动，放进 Job 对象：
// 结束时连子进程一起杀掉，并且不让它们往外发数据。固定用的预发布版本启动时不查更新（正式版本号的会查，
// 也没有选项能关），这道限制是第二道保险。
namespace external_code {

// 固定版本 v1.2.32-pre.1 的 e-packager.exe。
inline constexpr char kPackagerSha256[] = "921e713d2ab40be8652d449e8016194954b71e890c6133d66e461d60c681efde";

struct Options {
    std::wstring root;     // %LOCALAPPDATA%\ELinker，测试时换成别处
    std::wstring ide_dir;  // IDE 根目录：支持库从这里的 lib 加载，也是工作目录
    std::string packager_sha256 = kPackagerSha256;
    DWORD timeout_ms = 60000;
    HANDLE cancel = nullptr;  // 置位后立即中止，服务停止时用
};

std::wstring DefaultRoot();

// 解包 file，返回给 AI 看的结果。失败时抛 ToolError。同一时间（包括别的 IDE 进程）只跑一个。
// 要花几秒，只能在工作线程调用。
nlohmann::json Open(const std::wstring& file, const Options& options);

// 下面单独拿出来是为了不装 e-packager 也能测。

// 数一遍 directory 里解出来的代码：文件清单、程序集和子程序数量。
nlohmann::json Summarize(const std::wstring& directory);

// 只保留 external 目录里最近用过的 keep 份结果，顺带删掉上次没清干净的临时目录。
void Prune(const std::wstring& external, size_t keep);

}  // namespace external_code
