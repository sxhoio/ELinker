#pragma once

#include <windows.h>

#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <thread>

#include "app_data.h"
#include "function_ref.h"
#include "version.h"

// 检查更新和自动更新，对接 GitHub Releases。整个插件只有这里会访问外网。
//
// 联网和下载在临时线程里做，做完就退出。发现新版本只改变 Status，由界面显示；用户点了更新才下载和替换。
// 正在使用的插件文件不能覆盖，但能改名：旧文件改名留在原处，新文件换成它的名字，重启易语言后生效。

struct HttpReply {
    DWORD error = 0;  // 系统错误码，0 表示收到了完整的响应
    int status = 0;
    std::string body;
    std::wstring location;      // 不跟随跳转时，Location 头的内容
    size_t content_length = 0;  // Content-Length 头，没有时为 0
};

// 访问网络的部分，测试时换成假的。
class UpdateNetwork {
public:
    virtual ~UpdateNetwork() = default;
    // 已收到的字节数，和 content_length。
    using Progress = FunctionRef<void(size_t received, size_t total)>;
    // 下载一个地址，内容超过 limit 字节就放弃。每收到一段就调用 progress。
    // follow_redirects 为 false 时，遇到跳转直接返回那个回应。
    virtual HttpReply Get(const std::wstring& url, size_t limit, Progress progress, bool follow_redirects) = 0;
    // 在任何线程调用：正在进行的和以后的 Get 都立即返回 ERROR_CANCELLED。
    virtual void Cancel() = 0;
};

// 用系统的 WinHTTP。https_only 时不接受 http 地址；从 https 跳到 http 总是不允许。
std::unique_ptr<UpdateNetwork> MakeUpdateNetwork(bool https_only);

// 正式使用时全部用默认值，只有测试才传别的。
struct UpdateOptions {
    // 它跳转到最新版的页面，从跳转地址取版本号。不用 api.github.com：匿名访问时它按 IP 限次数。
    std::wstring latest_url = L"https://github.com/sxhoio/ELinker/releases/latest";
    std::wstring download_prefix = L"https://github.com/sxhoio/ELinker/releases/download/";  // 只从这下面下载
    std::string version = kVersion;
    std::wstring plugin_path;                // 空表示自己的文件
    std::shared_ptr<UpdateNetwork> network;  // 空表示 WinHTTP
    std::function<bool(const std::wstring& from, const std::wstring& to)> move;  // 改名，空表示 MoveFileEx
};

struct UpdateStatus {
    enum class State { kUnknown, kChecking, kUpToDate, kAvailable, kDownloading, kInstalled, kFailed };

    State state = State::kUnknown;
    std::string version;  // 比现在新的版本，没有时为空
    int percent = 0;      // kDownloading 时的进度
    std::wstring error;   // kFailed 时的原因，给用户看

    bool busy() const { return state == State::kChecking || state == State::kDownloading; }
};

// 除 Status 外都必须在 IDE 主线程调用，都立即返回。
class Updater {
public:
    explicit Updater(UpdateOptions options = {});
    // 取消正在做的事。只有已经开始替换文件时才等它做完。
    ~Updater();
    Updater(const Updater&) = delete;
    Updater& operator=(const Updater&) = delete;

    // 插件启动后调用一次：接着用上次检查的结果，到时间了就自动检查。
    void Start(const Config& config);
    // 离上次检查超过 24 小时才查。失败时只记日志。
    void CheckDaily();
    void SetAutoCheck(bool enabled) { auto_check_ = enabled; }

    // 用户点按钮。正在忙时什么都不做。
    void Check();
    void Install();

    // 可以在任何线程调用。
    UpdateStatus Status() const;
    // 状态变化时向 window 投递 message；传 nullptr 取消。同一时间只有一个接收者。
    void Observe(HWND window, UINT message);

private:
    struct Core;
    enum class Work { kDaily, kCheck, kInstall };

    void Run(Work work);

    const std::shared_ptr<Core> core_;  // 线程也持有一份
    std::thread thread_;
    bool auto_check_ = false;
    long long last_check_ = 0;
};

// candidate 是不是比 current 新。按数字逐段比较，缺的段当作 0；有一个不是版本号就返回 false。
bool IsNewerVersion(std::string_view candidate, std::string_view current);
// 是不是 32 位的支持库：x86 的 DLL，导出了 GetNewInf。
bool IsPluginFile(std::string_view bytes);
// 删除以前更新时留在插件旁边的旧文件，还有 IDE 在用的删不掉，留到下次。
void DeleteReplacedPlugins(const std::wstring& plugin_path);
// 自己的文件的完整路径。
std::wstring PluginPath();
