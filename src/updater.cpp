#include "updater.h"

#include <winhttp.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstring>
#include <ctime>
#include <mutex>
#include <optional>
#include <type_traits>

#include "hash.h"
#include "module.h"
#include "text.h"

namespace {

constexpr size_t kMaxReply = 1024 * 1024;       // SHA256SUMS.txt 和跳转回应都很小
constexpr size_t kMaxPlugin = 4 * 1024 * 1024;  // 插件本身约 1 MB
constexpr long long kCheckInterval = 24 * 60 * 60;
constexpr char kPluginName[] = "ELinker.fne";
constexpr char kHashListName[] = "SHA256SUMS.txt";

// ---------------------------------------------------------------- 网络

// 用到时才加载 winhttp.dll，不拖慢 IDE 启动。加载后不释放：它自己的线程可能还在收尾。
struct WinHttp {
#define ELINKER_WINHTTP(name) decltype(&::name) name = nullptr
    ELINKER_WINHTTP(WinHttpOpen);
    ELINKER_WINHTTP(WinHttpConnect);
    ELINKER_WINHTTP(WinHttpOpenRequest);
    ELINKER_WINHTTP(WinHttpSetOption);
    ELINKER_WINHTTP(WinHttpSetTimeouts);
    ELINKER_WINHTTP(WinHttpSetStatusCallback);
    ELINKER_WINHTTP(WinHttpSendRequest);
    ELINKER_WINHTTP(WinHttpReceiveResponse);
    ELINKER_WINHTTP(WinHttpQueryHeaders);
    ELINKER_WINHTTP(WinHttpReadData);
    ELINKER_WINHTTP(WinHttpCrackUrl);
    ELINKER_WINHTTP(WinHttpCloseHandle);
    ELINKER_WINHTTP(WinHttpGetIEProxyConfigForCurrentUser);
#undef ELINKER_WINHTTP
    bool ready = false;

    WinHttp() {
        // 写完整路径，只用系统目录里的那一份。
        wchar_t path[MAX_PATH];
        const UINT length = GetSystemDirectoryW(path, MAX_PATH);
        if (length == 0 || length + 13 > MAX_PATH) {
            return;
        }
        const HMODULE module = LoadLibraryExW((std::wstring(path) + L"\\winhttp.dll").c_str(), nullptr,
                                              LOAD_WITH_ALTERED_SEARCH_PATH);
        if (!module) {
            return;
        }
        const auto load = [&](auto& target, const char* name) {
            target = reinterpret_cast<std::remove_reference_t<decltype(target)>>(
                reinterpret_cast<void*>(GetProcAddress(module, name)));
            return target != nullptr;
        };
        ready = load(WinHttpOpen, "WinHttpOpen") && load(WinHttpConnect, "WinHttpConnect") &&
                load(WinHttpOpenRequest, "WinHttpOpenRequest") && load(WinHttpSetOption, "WinHttpSetOption") &&
                load(WinHttpSetTimeouts, "WinHttpSetTimeouts") &&
                load(WinHttpSetStatusCallback, "WinHttpSetStatusCallback") &&
                load(WinHttpSendRequest, "WinHttpSendRequest") &&
                load(WinHttpReceiveResponse, "WinHttpReceiveResponse") &&
                load(WinHttpQueryHeaders, "WinHttpQueryHeaders") && load(WinHttpReadData, "WinHttpReadData") &&
                load(WinHttpCrackUrl, "WinHttpCrackUrl") && load(WinHttpCloseHandle, "WinHttpCloseHandle") &&
                load(WinHttpGetIEProxyConfigForCurrentUser, "WinHttpGetIEProxyConfigForCurrentUser");
    }
};

const WinHttp& Api() {
    static const WinHttp api;
    return api;
}

// 一次请求和系统回调之间交换的内容。
struct Exchange {
    HANDLE closed;  // 请求句柄彻底关闭了，以后不会再有回调。OnStatus 里的汇编要求它是第一个成员
    HANDLE done;    // 刚才那一步做完了
    DWORD error = 0;
    DWORD length = 0;
    char buffer[16 * 1024];  // 取消后系统还可能写入，所以要活到请求彻底关闭
};

void CALLBACK RecordStatus(HINTERNET, DWORD_PTR context, DWORD status, LPVOID info, DWORD length) {
    auto& exchange = *reinterpret_cast<Exchange*>(context);
    switch (status) {
        case WINHTTP_CALLBACK_STATUS_REQUEST_ERROR:
            exchange.error = static_cast<const WINHTTP_ASYNC_RESULT*>(info)->dwError;
            break;
        case WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE:
        case WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE:
        case WINHTTP_CALLBACK_STATUS_READ_COMPLETE:
            exchange.error = 0;
            exchange.length = length;
            break;
        default:
            return;
    }
    SetEvent(exchange.done);
}

// WinHTTP 在系统线程里调用它。最后一次调用（HANDLE_CLOSING）发出信号后，插件随时可能被卸载，
// 所以不能再回到我们的代码：跳到 SetEvent，由它直接返回到 WinHTTP。
// 参数有 5 个而 SetEvent 只有 1 个，跳之前把返回地址和参数挪到栈上对应的位置。
__declspec(naked) void CALLBACK OnStatus(HINTERNET, DWORD_PTR, DWORD, LPVOID, DWORD) {
    __asm {
        cmp dword ptr [esp + 12], WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING
        je closing
        jmp RecordStatus
    closing:
        mov eax, [esp + 8]
        mov eax, [eax]
        mov ecx, [esp]
        mov [esp + 16], ecx
        mov [esp + 20], eax
        add esp, 16
        jmp dword ptr [SetEvent]
    }
}

class WinHttpNetwork : public UpdateNetwork {
public:
    explicit WinHttpNetwork(bool https_only) : https_only_(https_only) {}
    ~WinHttpNetwork() override { CloseHandle(cancel_); }

    HttpReply Get(const std::wstring& url, size_t limit, Progress progress, bool follow_redirects) override;
    void Cancel() override { SetEvent(cancel_); }

private:
    HINTERNET OpenSession() const;
    // 做一次请求，结果写进 reply，返回错误码。
    DWORD Transfer(HINTERNET request, Exchange& exchange, size_t limit, Progress progress, bool follow_redirects,
                   HttpReply& reply) const;
    DWORD Wait(BOOL started, const Exchange& exchange) const;

    const bool https_only_;
    const HANDLE cancel_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
};

HINTERNET WinHttpNetwork::OpenSession() const {
    const std::wstring agent = L"ELinker/" + FromUtf8(kVersion);
    HINTERNET session = Api().WinHttpOpen(agent.c_str(), WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                                          WINHTTP_NO_PROXY_BYPASS, WINHTTP_FLAG_ASYNC);
    if (!session) {
        // Windows 8.1 以前没有自动代理，自己读当前用户的代理设置。
        WINHTTP_CURRENT_USER_IE_PROXY_CONFIG user{};
        Api().WinHttpGetIEProxyConfigForCurrentUser(&user);
        const bool named = user.lpszProxy && *user.lpszProxy;
        const wchar_t* const bypass = user.lpszProxyBypass && *user.lpszProxyBypass ? user.lpszProxyBypass : nullptr;
        session = Api().WinHttpOpen(agent.c_str(),
                                    named ? WINHTTP_ACCESS_TYPE_NAMED_PROXY : WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                    named ? user.lpszProxy : WINHTTP_NO_PROXY_NAME,
                                    named ? bypass : WINHTTP_NO_PROXY_BYPASS, WINHTTP_FLAG_ASYNC);
        GlobalFree(user.lpszProxy);
        GlobalFree(user.lpszProxyBypass);
        GlobalFree(user.lpszAutoConfigUrl);
    }
    if (session) {
        // Windows 7 默认不用 TLS 1.2，要明确打开；它也不认识 TLS 1.3。
        DWORD protocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2 | WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3;
        if (!Api().WinHttpSetOption(session, WINHTTP_OPTION_SECURE_PROTOCOLS, &protocols, sizeof(protocols))) {
            protocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;
            Api().WinHttpSetOption(session, WINHTTP_OPTION_SECURE_PROTOCOLS, &protocols, sizeof(protocols));
        }
        Api().WinHttpSetTimeouts(session, 10'000, 10'000, 10'000, 15'000);
    }
    return session;
}

// 等刚开始的一步做完或者被取消。
DWORD WinHttpNetwork::Wait(BOOL started, const Exchange& exchange) const {
    if (!started) {
        return GetLastError();
    }
    const HANDLE events[] = {cancel_, exchange.done};
    return WaitForMultipleObjects(2, events, FALSE, INFINITE) == WAIT_OBJECT_0 ? ERROR_CANCELLED : exchange.error;
}

DWORD WinHttpNetwork::Transfer(HINTERNET request, Exchange& exchange, size_t limit, Progress progress,
                               bool follow_redirects, HttpReply& reply) const {
    // 不带也不存任何身份信息，也不自动登录代理。
    DWORD disabled = WINHTTP_DISABLE_COOKIES | WINHTTP_DISABLE_AUTHENTICATION;
    DWORD redirect = follow_redirects ? WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP
                                      : WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
    if (!Api().WinHttpSetOption(request, WINHTTP_OPTION_DISABLE_FEATURE, &disabled, sizeof(disabled)) ||
        !Api().WinHttpSetOption(request, WINHTTP_OPTION_REDIRECT_POLICY, &redirect, sizeof(redirect))) {
        return GetLastError();
    }
    if (const DWORD error = Wait(Api().WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                                                          WINHTTP_NO_REQUEST_DATA, 0, 0,
                                                          reinterpret_cast<DWORD_PTR>(&exchange)), exchange)) {
        return error;
    }
    if (const DWORD error = Wait(Api().WinHttpReceiveResponse(request, nullptr), exchange)) {
        return error;
    }
    DWORD status = 0;
    DWORD size = sizeof(status);
    if (!Api().WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                   WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX)) {
        return GetLastError();
    }
    reply.status = static_cast<int>(status);
    DWORD content_length = 0;
    size = sizeof(content_length);
    if (Api().WinHttpQueryHeaders(request, WINHTTP_QUERY_CONTENT_LENGTH | WINHTTP_QUERY_FLAG_NUMBER,
                                  WINHTTP_HEADER_NAME_BY_INDEX, &content_length, &size, WINHTTP_NO_HEADER_INDEX)) {
        reply.content_length = content_length;
    }
    wchar_t location[2048];
    size = sizeof(location);
    if (!follow_redirects && Api().WinHttpQueryHeaders(request, WINHTTP_QUERY_LOCATION, WINHTTP_HEADER_NAME_BY_INDEX,
                                                       location, &size, WINHTTP_NO_HEADER_INDEX)) {
        reply.location.assign(location, size / sizeof(wchar_t));
    }

    for (;;) {
        if (const DWORD error = Wait(
                Api().WinHttpReadData(request, exchange.buffer, sizeof(exchange.buffer), nullptr), exchange)) {
            return error;
        }
        if (exchange.length == 0) {
            return 0;
        }
        if (reply.body.size() + exchange.length > limit) {
            return ERROR_FILE_TOO_LARGE;
        }
        // 抛出去的话请求没关、回调还指着栈上的内存。
        try {
            reply.body.append(exchange.buffer, exchange.length);
        } catch (const std::bad_alloc&) {
            return ERROR_NOT_ENOUGH_MEMORY;
        }
        progress(reply.body.size(), reply.content_length);
    }
}

HttpReply WinHttpNetwork::Get(const std::wstring& url, size_t limit, Progress progress, bool follow_redirects) {
    HttpReply reply;
    if (!Api().ready) {
        reply.error = ERROR_MOD_NOT_FOUND;
        return reply;
    }
    URL_COMPONENTS parts{sizeof(parts)};
    parts.dwHostNameLength = parts.dwUrlPathLength = static_cast<DWORD>(-1);
    if (!Api().WinHttpCrackUrl(url.c_str(), 0, 0, &parts) ||
        (https_only_ && parts.nScheme != INTERNET_SCHEME_HTTPS)) {
        reply.error = ERROR_WINHTTP_UNRECOGNIZED_SCHEME;
        return reply;
    }
    const std::wstring host(parts.lpszHostName, parts.dwHostNameLength);
    const DWORD secure = parts.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0;

    const HINTERNET session = OpenSession();
    const HINTERNET connection = session ? Api().WinHttpConnect(session, host.c_str(), parts.nPort, 0) : nullptr;
    const HINTERNET request =
        connection ? Api().WinHttpOpenRequest(connection, L"GET", parts.lpszUrlPath, nullptr, WINHTTP_NO_REFERER,
                                              WINHTTP_DEFAULT_ACCEPT_TYPES, secure)
                   : nullptr;
    Exchange exchange{CreateEventW(nullptr, FALSE, FALSE, nullptr), CreateEventW(nullptr, FALSE, FALSE, nullptr)};
    DWORD_PTR context = reinterpret_cast<DWORD_PTR>(&exchange);
    // 没有 context 就收不到最后那次回调，所以先设它。
    if (request && Api().WinHttpSetOption(request, WINHTTP_OPTION_CONTEXT_VALUE, &context, sizeof(context)) &&
        Api().WinHttpSetStatusCallback(request, OnStatus,
                                       WINHTTP_CALLBACK_FLAG_ALL_COMPLETIONS | WINHTTP_CALLBACK_FLAG_HANDLES,
                                       0) != WINHTTP_INVALID_STATUS_CALLBACK) {
        reply.error = Transfer(request, exchange, limit, progress, follow_redirects, reply);
        // 没做完的请求也会就此停下。
        Api().WinHttpCloseHandle(request);
        WaitForSingleObject(exchange.closed, INFINITE);
    } else {
        reply.error = GetLastError();
        Api().WinHttpCloseHandle(request);
    }
    Api().WinHttpCloseHandle(connection);
    Api().WinHttpCloseHandle(session);
    CloseHandle(exchange.done);
    CloseHandle(exchange.closed);
    return reply;
}

// ---------------------------------------------------------------- 发布信息

// 一步没做成，message 给用户看。
struct UpdateError {
    std::wstring message;
};

struct Release {
    std::string version;
    std::wstring files;  // 这个版本的文件的下载地址，以 / 结尾
};

std::wstring ExplainNetworkError(DWORD error) {
    switch (error) {
        case ERROR_WINHTTP_TIMEOUT: return L"连接 GitHub 超时，请稍后再试";
        case ERROR_WINHTTP_NAME_NOT_RESOLVED: return L"找不到 GitHub 的地址，请检查网络";
        case ERROR_WINHTTP_CANNOT_CONNECT:
        case ERROR_WINHTTP_CONNECTION_ERROR: return L"连不上 GitHub，请检查网络或代理";
        case ERROR_WINHTTP_SECURE_FAILURE: return L"GitHub 的安全证书没有通过核对";
        case ERROR_WINHTTP_SECURE_CHANNEL_ERROR: return L"和 GitHub 建立安全连接失败";
        case ERROR_FILE_TOO_LARGE: return L"GitHub 返回的内容太大";
        default: return L"连接 GitHub 出错，错误码 " + std::to_wstring(error);
    }
}

std::wstring ExplainStatus(int status) {
    switch (status) {
        case 403:
        case 429: return L"GitHub 暂时限制了访问，请稍后再试";
        case 404: return L"GitHub 上还没有发布的版本";
        case 407: return L"代理服务器要求登录";
        default: return L"GitHub 返回错误 " + std::to_wstring(status);
    }
}

using VersionNumbers = std::array<unsigned, 4>;

std::optional<VersionNumbers> ParseVersion(std::string_view text) {
    VersionNumbers numbers{};
    size_t part = 0;
    size_t digits = 0;
    for (const char c : text) {
        if (c >= '0' && c <= '9' && digits < 9) {
            numbers[part] = numbers[part] * 10 + static_cast<unsigned>(c - '0');
            ++digits;
        } else if (c == '.' && digits > 0 && part + 1 < numbers.size()) {
            ++part;
            digits = 0;
        } else {
            return std::nullopt;
        }
    }
    return digits > 0 ? std::optional(numbers) : std::nullopt;
}

// 转成小写并核对格式，不对时返回空。
std::string NormalizeHash(std::string_view text) {
    std::string hash(text);
    for (char& c : hash) {
        c = c >= 'A' && c <= 'F' ? static_cast<char>(c - 'A' + 'a') : c;
    }
    const bool valid = hash.size() == 64 && hash.find_first_not_of("0123456789abcdef") == std::string::npos;
    return valid ? hash : std::string();
}

// 在 SHA256SUMS.txt 里找插件那一行，格式是“哈希  文件名”。
std::string FindHash(std::string_view list) {
    while (!list.empty()) {
        const std::string_view line = list.substr(0, list.find('\n'));
        list.remove_prefix(std::min(line.size() + 1, list.size()));
        const size_t name = line.find_first_not_of(" *", 64);
        if (name != std::string_view::npos && line.substr(name, line.find_last_not_of("\r ") + 1 - name) == kPluginName) {
            return NormalizeHash(line.substr(0, 64));
        }
    }
    return {};
}

// ---------------------------------------------------------------- 文件

std::string HashOf(std::string_view bytes) {
    Sha256Hash hash;
    hash.Add(bytes);
    return hash.Finish();
}

std::string HashFile(const std::wstring& path) {
    return HashOf(ReadFileBytes(path, 2 * kMaxPlugin));
}

// 和 scripts/install.ps1 的备份文件夹同名：年月日-时分秒-毫秒。
std::wstring TimeStamp() {
    SYSTEMTIME now;
    GetLocalTime(&now);
    wchar_t text[32];
    swprintf_s(text, L"%04d%02d%02d-%02d%02d%02d-%03d", now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute,
               now.wSecond, now.wMilliseconds);
    return text;
}

// 更新时放在插件旁边的文件。扩展名不能是 .fne，IDE 会把它们当成支持库。
std::wstring SiblingPrefix(const std::wstring& plugin_path) {
    return plugin_path.substr(0, plugin_path.find_last_of(L'\\') + 1) + L"ELinker-update-";
}

// 加上扩展名就是一个新文件的路径。几个 IDE 会同时更新，所以每次都不能重名。
std::wstring NewSibling(const std::wstring& plugin_path) {
    static std::atomic<unsigned> count = 0;
    return SiblingPrefix(plugin_path) + TimeStamp() + L"-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
           std::to_wstring(++count);
}

bool BackUp(const std::wstring& plugin_path) {
    std::wstring folder = InstallBackupFolder();
    CreateDirectoryW(folder.c_str(), nullptr);
    folder += L"\\" + TimeStamp();
    CreateDirectoryW(folder.c_str(), nullptr);
    const std::wstring copy = folder + L"\\ELinker.fne";
    return CopyFileW(plugin_path.c_str(), copy.c_str(), TRUE) && HashFile(copy) == HashFile(plugin_path);
}

// 几个 IDE 用同一个 lib 文件夹，替换文件时要一个一个来。
class ReplaceLock {
public:
    ReplaceLock() : mutex_(CreateMutexW(nullptr, FALSE, L"Local\\ELinkerUpdate")) {
        const DWORD result = mutex_ ? WaitForSingleObject(mutex_, 10'000) : WAIT_FAILED;
        owned_ = result == WAIT_OBJECT_0 || result == WAIT_ABANDONED;
    }
    ~ReplaceLock() {
        if (owned_) {
            ReleaseMutex(mutex_);
        }
        CloseHandle(mutex_);
    }
    ReplaceLock(const ReplaceLock&) = delete;
    ReplaceLock& operator=(const ReplaceLock&) = delete;
    bool owned() const { return owned_; }

private:
    const HANDLE mutex_;
    bool owned_ = false;
};

struct TemporaryFile {
    explicit TemporaryFile(std::wstring path) : path(std::move(path)) {}
    ~TemporaryFile() { DeleteFileW(path.c_str()); }  // 已经改名的话，这里什么也删不到
    TemporaryFile(const TemporaryFile&) = delete;
    TemporaryFile& operator=(const TemporaryFile&) = delete;
    const std::wstring path;
};

bool IsCheckDue(long long last, long long now) {
    return now - last >= kCheckInterval || now < last;  // 系统时间可能被往回调过
}

}  // namespace

// ---------------------------------------------------------------- 检查和更新

struct Updater::Core {
    explicit Core(UpdateOptions given) : options(std::move(given)) {
        if (options.plugin_path.empty()) {
            options.plugin_path = PluginPath();
        }
        if (!options.network) {
            options.network = MakeUpdateNetwork(true);
        }
        if (!options.move) {
            options.move = [](const std::wstring& from, const std::wstring& to) {
                return MoveFileExW(from.c_str(), to.c_str(), 0) != FALSE;
            };
        }
    }

    void Do(Work work, UpdateStatus before);
    void DoDaily();
    void DoCheck();
    void DoInstall();
    void Replace(const std::string& bytes, const std::string& sha256);

    // missing 是地址不存在时给用户看的原因。
    std::string Download(const std::wstring& url, size_t limit, const wchar_t* missing,
                         UpdateNetwork::Progress progress) const;
    Release FetchLatest() const;
    std::string FetchHash(const Release& release) const;
    UpdateStatus Known(const Config& config) const;
    void SetStatus(UpdateStatus next);
    void SetInstalled(const std::string& version);
    // 返回是不是已经开始替换文件。
    bool Cancel();
    bool BeginReplace();

    UpdateOptions options;
    mutable std::mutex mutex;  // 保护以下成员
    UpdateStatus status;
    HWND observer = nullptr;
    UINT message = 0;
    bool cancelled = false;
    bool replacing = false;
};

void Updater::Core::SetStatus(UpdateStatus next) {
    const std::lock_guard lock(mutex);
    status = std::move(next);
    if (observer) {
        PostMessageW(observer, message, 0, 0);
    }
}

void Updater::Core::SetInstalled(const std::string& version) {
    UpdateStatus next;
    next.state = UpdateStatus::State::kInstalled;
    next.version = version;
    SetStatus(std::move(next));
}

bool Updater::Core::Cancel() {
    const std::lock_guard lock(mutex);
    cancelled = true;
    options.network->Cancel();
    return replacing;
}

bool Updater::Core::BeginReplace() {
    const std::lock_guard lock(mutex);
    replacing = !cancelled;
    return replacing;
}

// 从上次保存的检查结果得到状态。
UpdateStatus Updater::Core::Known(const Config& config) const {
    UpdateStatus known;
    if (IsNewerVersion(config.latest_version, options.version)) {
        known.state = UpdateStatus::State::kAvailable;
        known.version = config.latest_version;
    } else if (!config.latest_version.empty() && !IsCheckDue(config.last_update_check, std::time(nullptr))) {
        known.state = UpdateStatus::State::kUpToDate;
    }
    return known;
}

std::string Updater::Core::Download(const std::wstring& url, size_t limit, const wchar_t* missing,
                                    UpdateNetwork::Progress progress) const {
    HttpReply reply = options.network->Get(url, limit, progress, true);
    if (reply.error) {
        throw UpdateError{ExplainNetworkError(reply.error)};
    }
    if (reply.status != 200) {
        throw UpdateError{reply.status == 404 ? std::wstring(missing) : ExplainStatus(reply.status)};
    }
    if (reply.content_length != 0 && reply.body.size() != reply.content_length) {
        throw UpdateError{L"下载的文件不完整，没有更新"};
    }
    return std::move(reply.body);
}

// latest_url 跳转到“…/releases/tag/<标签>”，一个发布都没有时跳到“…/releases”。
Release Updater::Core::FetchLatest() const {
    const HttpReply reply = options.network->Get(options.latest_url, kMaxReply, [](size_t, size_t) {}, false);
    if (reply.error) {
        throw UpdateError{ExplainNetworkError(reply.error)};
    }
    if (reply.status != 302 && reply.status != 200) {
        throw UpdateError{ExplainStatus(reply.status)};
    }
    const std::wstring releases = options.latest_url.substr(0, options.latest_url.find_last_of(L'/'));
    if (reply.status == 302 && reply.location == releases) {
        throw UpdateError{ExplainStatus(404)};
    }
    const std::wstring prefix = releases + L"/tag/";
    if (reply.status == 302 && reply.location.starts_with(prefix)) {
        const std::wstring tag = reply.location.substr(prefix.size());
        Release release{ToUtf8(tag), options.download_prefix + tag + L"/"};
        if (release.version.starts_with('v') || release.version.starts_with('V')) {
            release.version.erase(0, 1);
        }
        // 认得出的版本号只有数字和点，拼进下载地址是安全的。
        if (ParseVersion(release.version)) {
            return release;
        }
    }
    throw UpdateError{L"看不懂 GitHub 返回的内容"};
}

// 插件文件应有的哈希，取不到就抛出原因。
std::string Updater::Core::FetchHash(const Release& release) const {
    std::string list;
    try {
        list = Download(release.files + L"SHA256SUMS.txt", kMaxReply, L"最新版没有附带 SHA256SUMS.txt",
                        [](size_t, size_t) {});
    } catch (const UpdateError& failure) {
        throw UpdateError{L"取不到校验值，不能自动更新：" + failure.message};
    }
    std::string sha256 = FindHash(list);
    if (sha256.empty()) {
        throw UpdateError{L"SHA256SUMS.txt 里没有 ELinker.fne 的校验值，不能自动更新"};
    }
    return sha256;
}

// 在临时线程里执行。before 是开始之前的状态。
void Updater::Core::Do(Work work, UpdateStatus before) {
    std::wstring error;
    try {
        switch (work) {
            case Work::kDaily: DoDaily(); return;
            case Work::kCheck: DoCheck(); return;
            case Work::kInstall: DoInstall(); return;
        }
    } catch (const UpdateError& failure) {
        error = failure.message;
    } catch (const std::exception& failure) {
        error = L"出错了：" + FromUtf8(failure.what());
    }
    {
        const std::lock_guard lock(mutex);
        if (cancelled) {
            return;  // 正在退出
        }
    }
    Log((work == Work::kInstall ? L"更新失败：" : L"检查更新失败：") + error);
    if (work != Work::kDaily) {
        before.state = UpdateStatus::State::kFailed;
        before.error = error;
    }
    SetStatus(std::move(before));
}

void Updater::Core::DoDaily() {
    const Config config = LoadConfig();
    if (config.check_updates && IsCheckDue(config.last_update_check, std::time(nullptr))) {
        DoCheck();
    } else {
        SetStatus(Known(config));  // 别的 IDE 刚查过，或者关掉了自动检查
    }
}

void Updater::Core::DoCheck() {
    // 先记下时间：连不上时也要等明天再自动查。以前的“已是最新版”不再算数。
    EditConfig([&](Config& config) {
        config.last_update_check = std::time(nullptr);
        if (!IsNewerVersion(config.latest_version, options.version)) {
            config.latest_version.clear();
        }
    });
    const Release release = FetchLatest();
    EditConfig([&](Config& config) { config.latest_version = release.version; });
    Log(L"检查更新：最新版是 " + FromUtf8(release.version));

    UpdateStatus next;
    if (!IsNewerVersion(release.version, options.version)) {
        next.state = UpdateStatus::State::kUpToDate;
    } else {
        // 别的 IDE 可能已经换好了文件。取不到校验值也照样提示有新版本。
        bool installed = false;
        try {
            installed = HashFile(options.plugin_path) == FetchHash(release);
        } catch (const UpdateError& failure) {
            Log(L"检查更新：" + failure.message);
        }
        next.state = installed ? UpdateStatus::State::kInstalled : UpdateStatus::State::kAvailable;
        next.version = release.version;
    }
    SetStatus(std::move(next));
}

void Updater::Core::DoInstall() {
    const Release release = FetchLatest();
    if (!IsNewerVersion(release.version, options.version)) {
        UpdateStatus next;
        next.state = UpdateStatus::State::kUpToDate;
        SetStatus(std::move(next));
        return;
    }
    const std::string sha256 = FetchHash(release);
    if (HashFile(options.plugin_path) == sha256) {
        SetInstalled(release.version);
        return;
    }
    {
        // 先确认文件夹能写，免得下载完才发现。
        const TemporaryFile probe(NewSibling(options.plugin_path) + L".tmp");
        if (!WriteFileBytes(probe.path, {})) {
            throw UpdateError{L"没有权限修改易语言的 lib 文件夹，请到发布页下载"};
        }
    }

    UpdateStatus progress;
    progress.state = UpdateStatus::State::kDownloading;
    progress.version = release.version;
    const std::string bytes = Download(
        release.files + L"ELinker.fne", kMaxPlugin, L"最新版里没有 ELinker.fne，请稍后再试",
        [&](size_t received, size_t total) {
            // 没有 Content-Length 时不知道总大小，进度停在 0。
            const int percent = total ? static_cast<int>(std::min(received, total) * 100ull / total) : 0;
            if (percent != progress.percent) {
                progress.percent = percent;
                SetStatus(progress);
            }
        });
    if (HashOf(bytes) != sha256) {
        throw UpdateError{L"下载的文件和发布的不一致，没有更新"};
    }
    if (!IsPluginFile(bytes)) {
        throw UpdateError{L"下载的文件不是 ELinker 插件，没有更新"};
    }
    Replace(bytes, sha256);
    Log(L"已更新到 " + FromUtf8(release.version) + L"，重启易语言生效");
    SetInstalled(release.version);
}

void Updater::Core::Replace(const std::string& bytes, const std::string& sha256) {
    const std::wstring& plugin = options.plugin_path;
    const std::wstring base = NewSibling(plugin);
    const TemporaryFile fresh(base + L".tmp");
    if (!WriteFileBytes(fresh.path, bytes) || HashFile(fresh.path) != sha256) {
        throw UpdateError{L"写入新文件失败，没有更新"};
    }
    const ReplaceLock lock;
    if (!lock.owned()) {
        throw UpdateError{L"另一个易语言正在更新，请稍后再试"};
    }
    if (HashFile(plugin) == sha256) {
        return;  // 等锁的时候，别的 IDE 已经换好了
    }
    if (!BackUp(plugin)) {
        throw UpdateError{L"备份现在的文件失败，没有更新"};
    }
    if (!BeginReplace()) {
        throw UpdateError{L"已取消"};
    }
    const std::wstring old = base + L".old";
    if (!options.move(plugin, old)) {
        throw UpdateError{L"没有权限替换现在的文件，请到发布页下载"};
    }
    if (!options.move(fresh.path, plugin)) {
        if (!options.move(old, plugin)) {
            throw UpdateError{L"替换失败，也没能还原。请把 " + old + L" 改名为 ELinker.fne"};
        }
        throw UpdateError{L"替换文件失败，已还原成现在的版本"};
    }
}

Updater::Updater(UpdateOptions options) : core_(std::make_shared<Core>(std::move(options))) {}

Updater::~Updater() {
    if (!thread_.joinable()) {
        return;
    }
    const bool replacing = core_->Cancel();
    if (WaitForSingleObject(thread_.native_handle(), replacing ? 10'000 : 1'000) == WAIT_OBJECT_0) {
        thread_.join();
        return;
    }
    // 卡在系统函数里，不能一直等。让本模块留在进程里，线程自己会结束，它用到的内容都归它所有。
    HMODULE module;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                       reinterpret_cast<LPCWSTR>(ThisModule()), &module);
    thread_.detach();
}

void Updater::Start(const Config& config) {
    auto_check_ = config.check_updates;
    last_check_ = config.last_update_check;
    core_->SetStatus(core_->Known(config));
    CheckDaily();
}

void Updater::CheckDaily() {
    if (auto_check_ && IsCheckDue(last_check_, std::time(nullptr))) {
        Run(Work::kDaily);
    }
}

void Updater::Check() {
    Run(Work::kCheck);
}

void Updater::Install() {
    Run(Work::kInstall);
}

void Updater::Run(Work work) {
    const UpdateStatus before = Status();
    if (before.busy() || before.state == UpdateStatus::State::kInstalled) {
        return;
    }
    if (thread_.joinable()) {
        thread_.join();  // 上一次已经做完，马上就会结束
    }
    if (work != Work::kInstall) {
        last_check_ = std::time(nullptr);
    }
    UpdateStatus now = before;
    now.state = work == Work::kInstall ? UpdateStatus::State::kDownloading : UpdateStatus::State::kChecking;
    now.percent = 0;
    core_->SetStatus(std::move(now));
    thread_ = std::thread([core = core_, work, before] { core->Do(work, before); });
}

UpdateStatus Updater::Status() const {
    const std::lock_guard lock(core_->mutex);
    return core_->status;
}

void Updater::Observe(HWND window, UINT message) {
    const std::lock_guard lock(core_->mutex);
    core_->observer = window;
    core_->message = message;
}

// ---------------------------------------------------------------- 可以单独使用的部分

std::unique_ptr<UpdateNetwork> MakeUpdateNetwork(bool https_only) {
    return std::make_unique<WinHttpNetwork>(https_only);
}

bool IsNewerVersion(std::string_view candidate, std::string_view current) {
    const auto a = ParseVersion(candidate);
    const auto b = ParseVersion(current);
    return a && b && *a > *b;
}

bool IsPluginFile(std::string_view bytes) {
    // 内容来自网络，每次读取都要核对范围。
    const auto read = [&](size_t offset, auto& value) {
        if (offset > bytes.size() || bytes.size() - offset < sizeof(value)) {
            return false;
        }
        std::memcpy(&value, bytes.data() + offset, sizeof(value));
        return true;
    };
    IMAGE_DOS_HEADER dos;
    IMAGE_NT_HEADERS32 nt;
    if (!read(0, dos) || dos.e_magic != IMAGE_DOS_SIGNATURE || !read(static_cast<size_t>(dos.e_lfanew), nt) ||
        nt.Signature != IMAGE_NT_SIGNATURE || nt.FileHeader.Machine != IMAGE_FILE_MACHINE_I386 ||
        !(nt.FileHeader.Characteristics & IMAGE_FILE_DLL) ||
        nt.OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR32_MAGIC || nt.OptionalHeader.NumberOfRvaAndSizes == 0) {
        return false;
    }
    // 把内存里的位置换成文件里的位置。找不到时返回的位置一定超出范围。
    const size_t sections = static_cast<size_t>(dos.e_lfanew) + offsetof(IMAGE_NT_HEADERS32, OptionalHeader) +
                            nt.FileHeader.SizeOfOptionalHeader;
    const auto locate = [&](DWORD address) -> size_t {
        IMAGE_SECTION_HEADER section;
        for (size_t i = 0; i < nt.FileHeader.NumberOfSections && read(sections + i * sizeof(section), section); ++i) {
            if (address >= section.VirtualAddress && address - section.VirtualAddress < section.SizeOfRawData) {
                return section.PointerToRawData + (address - section.VirtualAddress);
            }
        }
        return std::string_view::npos;
    };
    IMAGE_EXPORT_DIRECTORY exports;
    if (!read(locate(nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT].VirtualAddress), exports)) {
        return false;
    }
    constexpr std::string_view kEntry("GetNewInf\0", 10);
    const size_t names = locate(exports.AddressOfNames);
    DWORD name;
    for (size_t i = 0; i < exports.NumberOfNames && names < bytes.size() && read(names + i * sizeof(name), name); ++i) {
        if (const size_t start = locate(name); start < bytes.size() && bytes.substr(start).starts_with(kEntry)) {
            return true;
        }
    }
    return false;
}

void DeleteReplacedPlugins(const std::wstring& plugin_path) {
    const std::wstring prefix = SiblingPrefix(plugin_path);
    const std::wstring folder = plugin_path.substr(0, plugin_path.find_last_of(L'\\') + 1);
    WIN32_FIND_DATAW found;
    const HANDLE search = FindFirstFileW((prefix + L"*").c_str(), &found);
    if (search == INVALID_HANDLE_VALUE) {
        return;
    }
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    const auto seconds = [](const FILETIME& time) {
        return (static_cast<unsigned long long>(time.dwHighDateTime) << 32 | time.dwLowDateTime) / 10'000'000;
    };
    do {
        const std::wstring name = found.cFileName;
        // 刚写的 .tmp 可能是另一个 IDE 正在更新。
        if (name.ends_with(L".old") ||
            (name.ends_with(L".tmp") && seconds(found.ftLastWriteTime) + 3600 < seconds(now))) {
            DeleteFileW((folder + name).c_str());
        }
    } while (FindNextFileW(search, &found));
    FindClose(search);
}

std::wstring PluginPath() {
    wchar_t path[MAX_PATH];
    const DWORD length = GetModuleFileNameW(ThisModule(), path, MAX_PATH);
    return std::wstring(path, length < MAX_PATH ? length : 0);
}
