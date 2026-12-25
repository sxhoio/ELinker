// 检查更新和自动更新：跳转和校验值的各种情况、下载核对、替换文件和还原、取消。
// 只用假的网络和本机的假服务器，不访问外网。
// 用法：updater_test <ELinker.fne 的路径>
#include "http_client.h"

#include <winhttp.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <ctime>
#include <functional>
#include <map>
#include <thread>
#include <vector>

#include "app_data.h"
#include "check.h"
#include "hash.h"
#include "text.h"
#include "updater.h"

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using State = UpdateStatus::State;
namespace fs = std::filesystem;

namespace {

const std::wstring kLatest = L"https://example.test/releases/latest";
const std::wstring kTags = L"https://example.test/releases/tag/";
const std::wstring kFiles = L"https://example.test/releases/download/";

class FakeNetwork : public UpdateNetwork {
public:
    HttpReply Get(const std::wstring& url, size_t limit, Progress progress, bool follow_redirects) override {
        ++requests;
        CHECK(follow_redirects == (url != kLatest));  // 只有查版本号时不跟随跳转
        if (url == hang) {
            WaitForSingleObject(cancel_, INFINITE);
            return {ERROR_CANCELLED};
        }
        const auto found = replies.find(url);
        HttpReply reply = found == replies.end() ? HttpReply{0, 404} : found->second;
        if (reply.body.size() > limit) {
            return {ERROR_FILE_TOO_LARGE};
        }
        progress(reply.body.size() / 2, reply.content_length);
        if (halfway) {
            halfway(url);
        }
        progress(reply.body.size(), reply.content_length);
        return reply;
    }
    void Cancel() override { SetEvent(cancel_); }

    std::map<std::wstring, HttpReply> replies;
    std::atomic<int> requests = 0;
    std::wstring hang;  // 这个地址一直没有回应，直到取消
    std::function<void(const std::wstring&)> halfway;

private:
    const HANDLE cancel_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
};

std::string HashOf(const std::string& bytes) {
    Sha256Hash hash;
    hash.Add(bytes);
    return hash.Finish();
}

std::string Read(const fs::path& path) {
    return ReadFileBytes(path.wstring(), 16 * 1024 * 1024);
}

// 能通过 IsPluginFile 的最小内容。Debug 版的插件超过自动更新的大小上限，装不上，安装测试用它代替。
std::string SmallPlugin() {
    constexpr DWORD kRaw = 0x200, kAddress = 0x1000;
    std::string bytes(2 * kRaw, '\0');
    const auto put = [&](size_t at, const auto& value) { std::memcpy(bytes.data() + at, &value, sizeof(value)); };
    IMAGE_DOS_HEADER dos{};
    dos.e_magic = IMAGE_DOS_SIGNATURE;
    dos.e_lfanew = sizeof(dos);
    put(0, dos);
    IMAGE_NT_HEADERS32 nt{};
    nt.Signature = IMAGE_NT_SIGNATURE;
    nt.FileHeader = {IMAGE_FILE_MACHINE_I386, 1, 0, 0, 0, sizeof(nt.OptionalHeader), IMAGE_FILE_DLL};
    nt.OptionalHeader.Magic = IMAGE_NT_OPTIONAL_HDR32_MAGIC;
    nt.OptionalHeader.NumberOfRvaAndSizes = IMAGE_NUMBEROF_DIRECTORY_ENTRIES;
    nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT].VirtualAddress = kAddress;
    put(sizeof(dos), nt);
    IMAGE_SECTION_HEADER section{};
    section.VirtualAddress = kAddress;
    section.SizeOfRawData = section.PointerToRawData = kRaw;
    put(sizeof(dos) + sizeof(nt), section);
    IMAGE_EXPORT_DIRECTORY exports{};
    exports.NumberOfNames = 1;
    exports.AddressOfNames = kAddress + sizeof(exports);
    put(kRaw, exports);
    put(kRaw + sizeof(exports), static_cast<DWORD>(kAddress + sizeof(exports) + sizeof(DWORD)));
    std::memcpy(bytes.data() + kRaw + sizeof(exports) + sizeof(DWORD), "GetNewInf", 10);
    return bytes;
}

// 一个放着插件的 lib 文件夹，加上假的发布。
struct Scene {
    explicit Scene(const fs::path& root) {
        static int number = 0;
        folder = root / ("lib" + std::to_string(++number));
        fs::create_directories(folder);
        plugin = folder / "ELinker.fne";
        WriteFileBytes(plugin.wstring(), "old plugin");
        SaveConfig({});
    }

    // 发布一个版本。
    void Publish(const std::wstring& name, const std::string& bytes) {
        tag = name;
        Latest() = {0, 302, "", kTags + tag};
        Plugin() = {0, 200, bytes, L"", bytes.size()};
        Hashes() = {0, 200, HashOf(bytes) + "  ELinker.fne\n"};
    }
    HttpReply& Latest() const { return network->replies[kLatest]; }
    HttpReply& Plugin() const { return network->replies[PluginUrl()]; }
    HttpReply& Hashes() const { return network->replies[kFiles + tag + L"/SHA256SUMS.txt"]; }
    std::wstring PluginUrl() const { return kFiles + tag + L"/ELinker.fne"; }

    UpdateOptions Options() const {
        UpdateOptions options;
        options.latest_url = kLatest;
        options.download_prefix = kFiles;
        options.version = "1.6";
        options.plugin_path = plugin.wstring();
        options.network = network;
        options.move = move;
        return options;
    }
    int Count(const wchar_t* extension) const {
        int count = 0;
        for (const auto& entry : fs::directory_iterator(folder)) count += entry.path().extension() == extension;
        return count;
    }
    // 什么都没有改变，也没有留下文件。
    bool Untouched() const { return Read(plugin) == "old plugin" && Count(L".tmp") == 0 && Count(L".old") == 0; }

    fs::path folder;
    fs::path plugin;
    std::wstring tag;
    std::shared_ptr<FakeNetwork> network = std::make_shared<FakeNetwork>();
    std::function<bool(const std::wstring&, const std::wstring&)> move;
};

UpdateStatus Finish(const Updater& updater) {
    for (int i = 0; i < 1000 && updater.Status().busy(); ++i) Sleep(10);
    return updater.Status();
}

UpdateStatus RunCheck(const Scene& scene) {
    Updater updater(scene.Options());
    updater.Check();
    return Finish(updater);
}

UpdateStatus RunInstall(const Scene& scene) {
    Updater updater(scene.Options());
    updater.Install();
    return Finish(updater);
}

bool FailedWith(const UpdateStatus& status, const wchar_t* text) {
    return status.state == State::kFailed && status.error.find(text) != std::wstring::npos;
}

void TestVersions() {
    CHECK(IsNewerVersion("1.10", "1.9") && !IsNewerVersion("1.9", "1.10"));
    CHECK(IsNewerVersion("2.0", "1.99") && IsNewerVersion("1.6.1", "1.6") && !IsNewerVersion("1.6.0", "1.6"));
    CHECK(!IsNewerVersion("1.6", "1.6") && !IsNewerVersion("1.5", "1.6"));
    CHECK(IsNewerVersion("1.5.2", "1.5.1") && IsNewerVersion("1.6", "1.5.2") && IsNewerVersion("1.10", "1.9.3"));
    for (const char* bad : {"", "v1.7", "1.", ".7", "1..7", "1.7-beta", "1.2.3.4.5", "99999999999", "1.7 "}) {
        CHECK(!IsNewerVersion(bad, "1.6") && !IsNewerVersion("1.7", bad));
    }
}

void TestPluginFile(const std::string& plugin) {
    CHECK(IsPluginFile(plugin));
    wchar_t path[MAX_PATH];
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    CHECK(!IsPluginFile(Read(path)));  // 是程序，不是 DLL
    GetModuleFileNameW(GetModuleHandleW(L"kernel32.dll"), path, MAX_PATH);
    CHECK(!IsPluginFile(Read(path)));  // 没有导出 GetNewInf
    CHECK(!IsPluginFile("") && !IsPluginFile("MZ") && !IsPluginFile("<html></html>"));

    std::string other = plugin;
    const auto header = *reinterpret_cast<const LONG*>(plugin.data() + offsetof(IMAGE_DOS_HEADER, e_lfanew));
    *reinterpret_cast<WORD*>(other.data() + header + 4) = IMAGE_FILE_MACHINE_AMD64;
    CHECK(!IsPluginFile(other));

    // 截断和改坏的内容不会读出界。
    for (size_t size = 0; size < plugin.size(); size += plugin.size() / 200) IsPluginFile(plugin.substr(0, size));
    for (size_t at = 0; at < 1024; ++at) {
        other = plugin;
        other[at] = '\xFF';
        IsPluginFile(other);
    }
    CHECK(!IsPluginFile(std::string_view(plugin).substr(0, 1024)));
}

void TestCheck(const TestData& data) {
    Scene scene(data.path);
    scene.Publish(L"v1.10", "x");
    UpdateStatus status = RunCheck(scene);
    CHECK(status.state == State::kAvailable && status.version == "1.10");
    Config config = LoadConfig();
    CHECK(config.latest_version == "1.10" && std::time(nullptr) - config.last_update_check < 60);

    for (const wchar_t* tag : {L"v1.6", L"1.5", L"v1.6.0"}) {
        scene.Publish(tag, "x");
        scene.network->requests = 0;
        status = RunCheck(scene);
        CHECK(status.state == State::kUpToDate && status.version.empty());
        CHECK(scene.network->requests == 1);  // 没有新版本就不取校验值
        CHECK(RunInstall(scene).state == State::kUpToDate && scene.Untouched());  // 绝不降级
    }

    // 别的 IDE 已经换好了文件。
    scene.Publish(L"v1.7", "old plugin");
    CHECK(RunCheck(scene).state == State::kInstalled);

    // 取不到校验值时照样提示有新版本，但不能安装。
    const std::pair<HttpReply, const wchar_t*> hashes[] = {
        {{0, 404}, L"没有附带 SHA256SUMS.txt"},
        {{0, 502}, L"502"},
        {{ERROR_WINHTTP_TIMEOUT}, L"超时"},
        {{0, 200, "x", L"", 2}, L"不完整"},
        {{0, 200, ""}, L"没有 ELinker.fne 的校验值"},
        {{0, 200, std::string(64, 'a') + "  ELinker-v1.7-win32.zip\n"}, L"没有 ELinker.fne 的校验值"},
        {{0, 200, "md5  ELinker.fne\n"}, L"没有 ELinker.fne 的校验值"},
        {{0, 200, std::string(64, 'z') + "  ELinker.fne\n"}, L"没有 ELinker.fne 的校验值"},
    };
    for (const auto& [reply, text] : hashes) {
        scene.Hashes() = reply;
        status = RunCheck(scene);
        CHECK(status.state == State::kAvailable && status.version == "1.7");
        status = RunInstall(scene);
        CHECK(FailedWith(status, L"校验值") && FailedWith(status, text) && scene.Untouched());
    }

    const std::pair<HttpReply, const wchar_t*> failures[] = {
        {{0, 404}, L"还没有发布"},
        {{0, 302, "", L"https://example.test/releases"}, L"还没有发布"},
        {{0, 403}, L"限制了访问"},
        {{0, 429}, L"限制了访问"},
        {{0, 407}, L"代理"},
        {{0, 502}, L"502"},
        {{0, 301, "", kTags + L"v1.7"}, L"301"},
        {{ERROR_WINHTTP_TIMEOUT}, L"超时"},
        {{ERROR_WINHTTP_NAME_NOT_RESOLVED}, L"找不到 GitHub"},
        {{ERROR_WINHTTP_CANNOT_CONNECT}, L"连不上 GitHub"},
        {{ERROR_WINHTTP_SECURE_FAILURE}, L"安全证书"},
        {{0, 200, "<html>"}, L"看不懂"},
        {{0, 302}, L"看不懂"},
        {{0, 302, "", L"/releases/tag/v1.7"}, L"看不懂"},
        {{0, 302, "", L"https://evil.test/releases/tag/v1.7"}, L"看不懂"},
        {{0, 302, "", L"https://example.test/other/releases/tag/v1.7"}, L"看不懂"},
        {{0, 302, "", L"https://example.test/login"}, L"看不懂"},
        {{0, 302, "", kTags}, L"看不懂"},
        {{0, 302, "", kTags + L"v"}, L"看不懂"},
        {{0, 302, "", kTags + L"nightly"}, L"看不懂"},
        {{0, 302, "", kTags + L"v1.7-beta"}, L"看不懂"},
        {{0, 302, "", kTags + L"v1.7/../../evil"}, L"看不懂"},
        {{0, 302, "", kTags + L"v1.7?x=1"}, L"看不懂"},
    };
    for (const auto& [reply, text] : failures) {
        scene.Latest() = reply;
        CHECK(FailedWith(RunCheck(scene), text));
        CHECK(FailedWith(RunInstall(scene), text) && scene.Untouched());
    }
}

void TestDaily(const TestData& data) {
    Scene scene(data.path);
    scene.Publish(L"v1.7", "x");
    const auto start = [&](const Config& saved, const Config& loaded) {
        SaveConfig(saved);
        scene.network->requests = 0;
        Updater updater(scene.Options());
        updater.Start(loaded);
        Finish(updater);
        updater.CheckDaily();  // 相当于打开设置页，不会再查
        return Finish(updater);
    };
    const long long now = std::time(nullptr);

    UpdateStatus status = start({}, {});
    CHECK(status.state == State::kAvailable && scene.network->requests == 2);  // 版本号和校验值

    // 不到 24 小时：不联网，接着用上次的结果。
    status = start({true, true, now - 3600, "1.7"}, {true, true, now - 3600, "1.7"});
    CHECK(status.state == State::kAvailable && status.version == "1.7" && scene.network->requests == 0);
    status = start({true, true, now - 3600, "1.6"}, {true, true, now - 3600, "1.6"});
    CHECK(status.state == State::kUpToDate && scene.network->requests == 0);
    status = start({true, true, now - 3600, ""}, {true, true, now - 3600, ""});
    CHECK(status.state == State::kUnknown && scene.network->requests == 0);

    // 过了 24 小时，或者系统时间被往回调过。
    CHECK(start({true, true, now - 86401}, {true, true, now - 86401}).version == "1.7" && scene.network->requests == 2);
    CHECK(start({true, true, now + 9999}, {true, true, now + 9999}).version == "1.7" && scene.network->requests == 2);
    // 关掉了。
    CHECK(start({true, false}, {true, false}).state == State::kUnknown && scene.network->requests == 0);
    // 别的 IDE 刚查过，用它的结果。
    status = start({true, true, now, "1.8"}, {true, true, now - 86401, "1.6"});
    CHECK(status.version == "1.8" && scene.network->requests == 0);

    // 自动检查失败：不改变状态，今天不再试，其他设置不变。
    scene.Latest() = {ERROR_WINHTTP_TIMEOUT};
    status = start({false, true, 0, "1.7"}, {false, true, 0, "1.7"});
    CHECK(status.state == State::kAvailable && status.version == "1.7" && status.error.empty());
    CHECK(scene.network->requests == 1);
    const Config config = LoadConfig();
    CHECK(!config.allow_connections && config.check_updates && config.last_update_check >= now);
    CHECK(Read(data.path / "ELinker" / "logs" / "ELinker.log").find("检查更新失败：连接 GitHub 超时") != std::string::npos);
}

void TestInstall(const TestData& data, const std::string& plugin) {
    {
        Scene scene(data.path);
        scene.Publish(L"v1.7", plugin);
        const UpdateStatus status = RunInstall(scene);
        CHECK(status.state == State::kInstalled && status.version == "1.7");
        CHECK(Read(scene.plugin) == plugin && scene.Count(L".old") == 1 && scene.Count(L".tmp") == 0);
        CHECK(scene.Count(L".fne") == 1);
        int backups = 0;
        std::error_code missing;  // 没装上时这个文件夹不存在，算检查失败
        for (const auto& entry : fs::directory_iterator(InstallBackupFolder(), missing)) {
            backups += Read(entry.path() / "ELinker.fne") == "old plugin";
        }
        CHECK(backups == 1);
        DeleteReplacedPlugins(scene.plugin.wstring());
        CHECK(scene.Count(L".old") == 0 && Read(scene.plugin) == plugin);
    }
    {
        // SHA256SUMS.txt 里还有别的文件。
        Scene scene(data.path);
        scene.Publish(L"v1.7", plugin);
        scene.Hashes().body = "\n" + std::string(64, 'a') + "  other.zip\r\n" + HashOf(plugin) + " *ELinker.fne\r\n";
        CHECK(RunInstall(scene).state == State::kInstalled && Read(scene.plugin) == plugin);
    }
    // 进度按 Content-Length 算；没有这个头也能下载，只是没有进度。
    for (const bool known : {true, false}) {
        Scene scene(data.path);
        scene.Publish(L"v1.7", plugin);
        if (!known) scene.Plugin().content_length = 0;
        Updater updater(scene.Options());
        int percent = -1;
        scene.network->halfway = [&](const std::wstring& url) {
            if (url == scene.PluginUrl()) percent = updater.Status().percent;
        };
        updater.Install();
        CHECK(Finish(updater).state == State::kInstalled && Read(scene.plugin) == plugin);
        CHECK(known ? percent >= 49 && percent <= 50 : percent == 0);
    }
    {
        Scene scene(data.path);
        const auto fails = [&](const wchar_t* text) { return FailedWith(RunInstall(scene), text) && scene.Untouched(); };
        scene.Publish(L"v1.7", plugin);
        scene.Plugin().content_length = plugin.size() + 1;
        CHECK(fails(L"不完整"));
        // 没有 Content-Length 时，不完整的文件靠校验值挡住。
        scene.Plugin() = {0, 200, plugin.substr(0, plugin.size() - 1)};
        CHECK(fails(L"不一致"));
        scene.Plugin() = {0, 200, std::string(4 * 1024 * 1024 + 1, 'x')};
        CHECK(fails(L"太大"));
        scene.Plugin() = {0, 404};
        CHECK(fails(L"最新版里没有 ELinker.fne"));
        scene.Plugin() = {ERROR_WINHTTP_TIMEOUT};
        CHECK(fails(L"超时"));
        scene.Publish(L"v1.7", plugin);
        scene.Hashes().body = std::string(64, '0') + "  ELinker.fne\n";
        CHECK(fails(L"不一致"));
        scene.Publish(L"v1.7", "not a plugin");
        CHECK(fails(L"不是 ELinker 插件"));
    }
    {
        // 改名失败。
        Scene scene(data.path);
        scene.Publish(L"v1.7", plugin);
        int moves = 0;
        int failing = 1;
        scene.move = [&](const std::wstring& from, const std::wstring& to) {
            ++moves;
            return moves < failing && MoveFileW(from.c_str(), to.c_str());
        };
        CHECK(FailedWith(RunInstall(scene), L"没有权限替换") && moves == 1 && scene.Untouched());
        scene.move = [&](const std::wstring& from, const std::wstring& to) {
            ++moves;
            return moves != 2 && MoveFileW(from.c_str(), to.c_str());
        };
        moves = 0;
        const UpdateStatus status = RunInstall(scene);
        CHECK(FailedWith(status, L"已还原") && moves == 3 && scene.Untouched());
        failing = 2;
        scene.move = [&](const std::wstring& from, const std::wstring& to) {
            ++moves;
            return moves < failing && MoveFileW(from.c_str(), to.c_str());
        };
        moves = 0;
        CHECK(FailedWith(RunInstall(scene), L"改名为 ELinker.fne") && scene.Count(L".old") == 1);  // 说明旧文件在哪
    }
    {
        // 文件夹不能写：下载之前就说明。
        Scene scene(data.path);
        scene.Publish(L"v1.7", plugin);
        scene.plugin = scene.folder / "missing" / "ELinker.fne";
        CHECK(FailedWith(RunInstall(scene), L"没有权限") && scene.network->requests == 2);  // 没有下载插件
    }
    {
        // 失败后还记得有新版本，可以重试。
        Scene scene(data.path);
        scene.Publish(L"v1.7", plugin);
        Updater updater(scene.Options());
        updater.Check();
        Finish(updater);
        scene.Plugin().body[0] = 'X';
        updater.Install();
        const UpdateStatus status = Finish(updater);
        CHECK(status.state == State::kFailed && status.version == "1.7");
        scene.Publish(L"v1.7", plugin);
        updater.Install();
        CHECK(Finish(updater).state == State::kInstalled);
        const int requests = scene.network->requests;
        updater.Check();  // 装好以后不用再查
        updater.Install();
        CHECK(updater.Status().state == State::kInstalled && scene.network->requests == requests);
    }
}

// 几个 IDE 都加载着插件，同时更新。loadable 是真的插件，update 是要换上的内容。
void TestSeveralIdes(const TestData& data, const std::string& loadable, const std::string& update) {
    Scene scene(data.path);
    WriteFileBytes(scene.plugin.wstring(), loadable);
    const std::string next = update + "newer";
    scene.Publish(L"v1.7", next);
    const HMODULE loaded = LoadLibraryW(scene.plugin.c_str());
    CHECK(loaded != nullptr);
    {
        std::vector<std::unique_ptr<Updater>> ides;
        for (int i = 0; i < 4; ++i) ides.push_back(std::make_unique<Updater>(scene.Options()));
        for (const auto& ide : ides) ide->Install();
        for (const auto& ide : ides) CHECK(Finish(*ide).state == State::kInstalled);
    }
    CHECK(Read(scene.plugin) == next && scene.Count(L".old") == 1 && scene.Count(L".tmp") == 0);
    DeleteReplacedPlugins(scene.plugin.wstring());
    CHECK(scene.Count(L".old") == 1);  // 还在用，删不掉
    FreeLibrary(loaded);

    // 刚写的 .tmp 可能是别人正在更新，旧的才删。不是我们的文件不碰。
    const auto put = [&](const wchar_t* name) { WriteFileBytes((scene.folder / name).wstring(), "x"); };
    put(L"ELinker-update-1.tmp");
    put(L"ELinker-update-2.tmp");
    put(L"ELinker-1.4.old");
    fs::last_write_time(scene.folder / "ELinker-update-2.tmp", fs::file_time_type::clock::now() - 2h);
    DeleteReplacedPlugins(scene.plugin.wstring());
    CHECK(scene.Count(L".old") == 1 && fs::exists(scene.folder / "ELinker-1.4.old"));
    CHECK(scene.Count(L".tmp") == 1 && fs::exists(scene.folder / "ELinker-update-1.tmp"));
}

// 收一个请求，按 handle 的意思回应。
class Server {
public:
    explicit Server(std::function<void(SOCKET, const std::string&)> handle) : handle_(std::move(handle)) {
        sockaddr_in address = Loopback(0);
        bind(listener_, reinterpret_cast<const sockaddr*>(&address), sizeof(address));
        listen(listener_, 5);
        int size = sizeof(address);
        getsockname(listener_, reinterpret_cast<sockaddr*>(&address), &size);
        port = ntohs(address.sin_port);
        thread_ = std::thread([this] {
            for (SOCKET client; (client = accept(listener_, nullptr, nullptr)) != INVALID_SOCKET; closesocket(client)) {
                std::string request;
                char buffer[4096];
                while (request.find("\r\n\r\n") == std::string::npos) {
                    const int count = recv(client, buffer, sizeof(buffer), 0);
                    if (count <= 0) break;
                    request.append(buffer, static_cast<size_t>(count));
                    if (!request.starts_with("GET ")) break;  // 对方想用 TLS，这里不会
                }
                handle_(client, request);
            }
        });
    }
    ~Server() {
        closesocket(listener_);
        thread_.join();
    }
    std::wstring Url(const wchar_t* path = L"/") const {
        return L"http://127.0.0.1:" + std::to_wstring(port) + path;
    }
    int port = 0;

private:
    const std::function<void(SOCKET, const std::string&)> handle_;
    const SOCKET listener_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    std::thread thread_;
};

void Send(SOCKET client, const std::string& text) {
    send(client, text.data(), static_cast<int>(text.size()), 0);
}

// 等对方断开。
void WaitClosed(SOCKET client) {
    char byte;
    while (recv(client, &byte, 1, 0) > 0) {}
}

void TestWinHttp() {
    const std::string content(100'000, 'x');
    std::string request;
    std::atomic<int> files = 0;
    Server server([&](SOCKET client, const std::string& received) {
        if (received.starts_with("GET /file ")) {
            request = received;
            ++files;
            Send(client, "HTTP/1.1 200 OK\r\nContent-Length: 100000\r\nSet-Cookie: a=b\r\n\r\n" + content);
        } else if (received.starts_with("GET /moved ")) {
            Send(client, "HTTP/1.1 302 Found\r\nLocation: /file\r\nSet-Cookie: a=b\r\nContent-Length: 0\r\n\r\n");
        } else if (received.starts_with("GET /unsized ")) {
            Send(client, "HTTP/1.1 200 OK\r\nConnection: close\r\n\r\n" + content);
        } else if (received.starts_with("GET /cut ")) {
            Send(client, "HTTP/1.1 200 OK\r\nContent-Length: 100000\r\n\r\nabc");
        } else if (received.starts_with("GET /silent ")) {
            WaitClosed(client);
        } else if (received.starts_with("GET /stuck ")) {
            Send(client, "HTTP/1.1 200 OK\r\nContent-Length: 100000\r\n\r\nabc");
            WaitClosed(client);
        } else {
            Send(client, "HTTP/1.1 404 Not Found\r\nContent-Length: 2\r\n\r\n{}");
        }
    });
    const auto get = [&](UpdateNetwork& network, const std::wstring& url, size_t limit = 1 << 20, bool follow = true) {
        return network.Get(url, limit, [](size_t, size_t) {}, follow);
    };
    const auto network = MakeUpdateNetwork(false);
    HttpReply reply = get(*network, server.Url(L"/moved"), 1 << 20, false);
    CHECK(reply.error == 0 && reply.status == 302 && reply.location == L"/file" && reply.body.empty());
    CHECK(files == 0);  // 没有跟过去
    reply = get(*network, server.Url(L"/moved"));
    CHECK(reply.error == 0 && reply.status == 200 && reply.body == content && reply.content_length == content.size());
    CHECK(files == 1 && reply.location.empty());
    std::printf("%s", request.c_str());
    // 除了必需的头，只有 User-Agent，跳转以后也不带 Cookie。
    CHECK(request.find("\r\nUser-Agent: ELinker/" + std::string(kVersion) + "\r\n") != std::string::npos);
    CHECK(request.find("\r\nHost: ") != std::string::npos && request.find("\r\nConnection: ") != std::string::npos);
    CHECK(std::count(request.begin(), request.end(), '\n') == 5);  // 请求行、上面三个头、空行
    for (const bool sized : {true, false}) {
        size_t seen = 0;
        bool increasing = true;
        reply = network->Get(
            server.Url(sized ? L"/file" : L"/unsized"), 1 << 20,
            [&](size_t received, size_t total) {
                increasing = increasing && received > seen && total == (sized ? content.size() : 0);
                seen = received;
            },
            true);
        CHECK(reply.error == 0 && reply.body == content && seen == content.size() && increasing);
        CHECK(reply.content_length == (sized ? content.size() : 0));
    }
    reply = get(*network, server.Url(L"/missing"));
    CHECK(reply.error == 0 && reply.status == 404 && reply.body == "{}");
    CHECK(get(*network, server.Url(L"/file"), 99'999).error == ERROR_FILE_TOO_LARGE);
    CHECK(get(*network, server.Url(L"/file"), 100'000).error == 0);
    reply = get(*network, server.Url(L"/cut"));
    std::printf("cut: error %lu, %zu bytes\n", reply.error, reply.body.size());
    CHECK(reply.error != 0 || reply.body.size() == 3);
    CHECK(get(*network, L"not a url").error != 0);

    // 正式版只接受 https；对方不会 TLS 时报错，不会退回明文。
    const auto strict = MakeUpdateNetwork(true);
    CHECK(get(*strict, server.Url(L"/file")).error == ERROR_WINHTTP_UNRECOGNIZED_SCHEME);
    reply = get(*strict, L"https" + server.Url(L"/file").substr(4));
    std::printf("tls: error %lu\n", reply.error);
    CHECK(reply.error != 0 && reply.body.empty());

    // 没有人监听的端口。
    int closed_port = 0;
    { closed_port = Server([](SOCKET, const std::string&) {}).port; }
    reply = get(*network, L"http://127.0.0.1:" + std::to_wstring(closed_port) + L"/");
    std::printf("refused: error %lu\n", reply.error);
    CHECK(reply.error == ERROR_WINHTTP_CANNOT_CONNECT);

    // 任何阶段都能立即取消：连接没有回音、不回应、发了一半停住。第一个是文档专用的地址，不会有人回应。
    for (const std::wstring& url : {std::wstring(L"http://192.0.2.1/"), server.Url(L"/silent"), server.Url(L"/stuck")}) {
        const auto cancelled = MakeUpdateNetwork(false);
        DWORD error = 0;
        Clock::time_point finished;
        std::thread worker([&] {
            error = get(*cancelled, url).error;
            finished = Clock::now();
        });
        Sleep(500);
        const auto start = Clock::now();
        cancelled->Cancel();
        worker.join();
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(finished - start).count();
        std::printf("cancel %ls: %lld ms\n", url.c_str(), elapsed);
        // 有的网络会马上报告第一个地址不通，那就没有可取消的。
        CHECK((error == ERROR_CANCELLED && elapsed < 1000) || (url.ends_with(L".1/") && elapsed < 0));
        CHECK(get(*cancelled, server.Url(L"/file")).error == ERROR_CANCELLED);  // 取消以后不再联网
    }
    // 反复开始和取消，不留下对已释放内存的写入。
    for (int i = 0; i < 100; ++i) {
        const auto cancelled = MakeUpdateNetwork(false);
        std::thread worker([&] { get(*cancelled, server.Url(i % 2 ? L"/file" : L"/stuck")); });
        Sleep(static_cast<DWORD>(i % 7));
        cancelled->Cancel();
        worker.join();
    }
}

void TestCancel(const TestData& data) {
    {
        Scene scene(data.path);
        scene.network->hang = kLatest;
        auto updater = std::make_unique<Updater>(scene.Options());
        updater->Install();
        CHECK(updater->Status().state == State::kDownloading);
        updater->Check();  // 正在忙，不会重复开始
        Sleep(100);
        CHECK(scene.network->requests == 1);
        const auto start = Clock::now();
        updater.reset();
        CHECK(Clock::now() - start < 1s && scene.Untouched());
    }
    // 下载插件的途中取消。
    Scene scene(data.path);
    scene.Publish(L"v1.7", "x");
    scene.network->hang = scene.PluginUrl();
    auto updater = std::make_unique<Updater>(scene.Options());
    updater->Install();
    for (int i = 0; i < 500 && scene.network->requests < 3; ++i) Sleep(10);
    CHECK(scene.network->requests == 3);
    const auto start = Clock::now();
    updater.reset();
    CHECK(Clock::now() - start < 1s && scene.Untouched());
}

void TestConfig() {
    SaveConfig({false, false, 123, "1.7"});
    EditConfig([](Config& config) { config.allow_connections = true; });
    const Config config = LoadConfig();
    CHECK(config.allow_connections && !config.check_updates && config.last_update_check == 123 && config.latest_version == "1.7");
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc != 2) {
        std::puts("usage: updater_test <ELinker.fne>");
        return 2;
    }
    const TestData data;
    const WinsockScope winsock;
    const std::string plugin = Read(argv[1]);
    TestVersions();
    TestPluginFile(plugin);
    TestConfig();
    TestCheck(data);
    TestDaily(data);
    // 和 updater.cpp 的 kMaxPlugin 一样。
    const std::string update = plugin.size() > 4 * 1024 * 1024 ? SmallPlugin() : plugin;
    CHECK(IsPluginFile(SmallPlugin()));
    TestInstall(data, update);
    TestSeveralIdes(data, plugin, update);
    TestCancel(data);
    TestWinHttp();
    return Failures();
}
