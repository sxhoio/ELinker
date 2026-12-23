#include "external_code.h"

#include <bcrypt.h>

#include <algorithm>
#include <vector>

#include "app_data.h"
#include "arguments.h"
#include "function_ref.h"
#include "mcp.h"
#include "text.h"

using nlohmann::json;

namespace external_code {
namespace {

constexpr size_t kKeep = 5;
constexpr unsigned long long kMaxSource = 200ull << 20;
constexpr size_t kMaxOutput = 4u << 20;    // e-packager 的输出最多收这么多
constexpr DWORD kAfterResult = 200;        // 结果行之后再等一会儿提示信息，不等它查更新
constexpr size_t kMaxListed = 60;          // 代码文件超过这么多时按目录汇总
constexpr size_t kListedLargest = 20;
constexpr wchar_t kMarker[] = L"\\.elinker.json";

struct Handle {
    HANDLE value = nullptr;
    Handle() = default;
    explicit Handle(HANDLE handle) : value(handle == INVALID_HANDLE_VALUE ? nullptr : handle) {}
    ~Handle() { Close(); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    void Close() {
        if (value) {
            CloseHandle(value);
            value = nullptr;
        }
    }
};

// 抛错集中在这里：每个抛出点各自构造异常要多占几百字节。
[[noreturn]] __declspec(noinline) void Fail(const std::string& message) {
    throw ToolError(message);
}

// 下面两个同样是为了省代码：直接写 result[键] = 值、list.push_back(值)，每一处都会展开一份。
__declspec(noinline) void Merge(json& object, std::initializer_list<std::pair<const char*, json>> members) {
    for (const auto& [key, value] : members) {
        object[key] = value;
    }
}

__declspec(noinline) void Say(json& list, const char* text) {
    list.push_back(text);
}

// 对象里的文本字段；没有、不是文本、或者 object 根本不是对象时返回空。
std::string Text(const json& object, const char* key) {
    const auto found = object.find(key);
    return found != object.end() && found->is_string() ? found->get<std::string>() : std::string();
}

// ---------------------------------------------------------------- 文件

// 对文件夹里的每一项调用 each，不含 . 和 ..。
void ForEach(const std::wstring& folder, FunctionRef<void(const WIN32_FIND_DATAW&)> each) {
    WIN32_FIND_DATAW data;
    const HANDLE find = FindFirstFileW((folder + L"\\*").c_str(), &data);
    if (find == INVALID_HANDLE_VALUE) {
        return;
    }
    do {
        if (wcscmp(data.cFileName, L".") != 0 && wcscmp(data.cFileName, L"..") != 0) {
            each(data);
        }
    } while (FindNextFileW(find, &data));
    FindClose(find);
}

void RemoveTree(const std::wstring& path) {
    const DWORD attributes = GetFileAttributesW(path.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES) {
        return;
    }
    if (!(attributes & FILE_ATTRIBUTE_DIRECTORY)) {
        DeleteFileW(path.c_str());
        return;
    }
    if (!(attributes & FILE_ATTRIBUTE_REPARSE_POINT)) {  // 链接只删它自己，不进去
        ForEach(path, [&](const WIN32_FIND_DATAW& data) { RemoveTree(path + L"\\" + data.cFileName); });
    }
    RemoveDirectoryW(path.c_str());
}

bool Exists(const std::wstring& path) {
    return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
}

std::string Hex(const unsigned char* bytes, size_t size) {
    std::string text;
    for (size_t i = 0; i < size; ++i) {
        text += "0123456789abcdef"[bytes[i] >> 4];
        text += "0123456789abcdef"[bytes[i] & 15];
    }
    return text;
}

// 分块算，不把整个文件读进 32 位 IDE 的内存。打不开返回空。
std::string HashFile(const std::wstring& path) {
    const Handle file(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                  nullptr, OPEN_EXISTING, 0, nullptr));
    BCRYPT_HASH_HANDLE hash = nullptr;
    if (!file.value || BCryptCreateHash(BCRYPT_SHA256_ALG_HANDLE, &hash, nullptr, 0, nullptr, 0, 0) != 0) {
        return {};
    }
    std::string buffer(65536, '\0');
    DWORD read = 0;
    BOOL ok;
    while ((ok = ReadFile(file.value, buffer.data(), static_cast<DWORD>(buffer.size()), &read, nullptr)) && read > 0) {
        BCryptHashData(hash, reinterpret_cast<PUCHAR>(buffer.data()), read, 0);
    }
    unsigned char digest[32];
    const bool done = BCryptFinishHash(hash, digest, sizeof(digest), 0) == 0;
    BCryptDestroyHash(hash);
    return ok && done ? Hex(digest, sizeof(digest)) : std::string();
}

std::string HashText(std::string_view text) {
    unsigned char digest[32] = {};
    BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, reinterpret_cast<PUCHAR>(const_cast<char*>(text.data())),
               static_cast<ULONG>(text.size()), digest, sizeof(digest));
    return Hex(digest, sizeof(digest));
}

unsigned long long Value(DWORD high, DWORD low) {
    return (static_cast<unsigned long long>(high) << 32) | low;
}

std::string WithoutBom(std::string text) {
    if (text.starts_with("\xEF\xBB\xBF")) {
        text.erase(0, 3);
    }
    return text;
}

// ---------------------------------------------------------------- 运行 e-packager

struct Run {
    std::string output;  // 标准输出和错误输出
    DWORD exit_code = 0;
    enum class End { kResult, kExited, kTimeout, kCancelled } end = End::kExited;
};

// 第一个以 prefix 开头的行的位置。
size_t FindLine(const std::string& output, std::string_view prefix) {
    size_t at = output.find(prefix);
    while (at != std::string::npos && at != 0 && output[at - 1] != '\n') {
        at = output.find(prefix, at + 1);
    }
    return at;
}

// 输出里有没有完整的结果行。
bool HasResult(const std::string& output) {
    for (const char* prefix : {"unpack: ", "unpack failed: "}) {
        const size_t at = FindLine(output, prefix);
        if (at != std::string::npos && output.find('\n', at) != std::string::npos) {
            return true;
        }
    }
    return false;
}

[[noreturn]] void CannotStart(const char* step) {
    Fail(std::string("启动 e-packager 失败（") + step + "，错误 " + std::to_string(GetLastError()) +
                    "）。没有解包");
}

Run Launch(const std::wstring& exe, std::wstring command, const Options& options) {
    static LONG serial = 0;
    const std::wstring unique =
        std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(InterlockedIncrement(&serial));

    // 看不见的独立桌面：支持库弹什么框、建什么窗口都到不了用户面前。
    const std::wstring desktop_name = L"ELinkerPack" + unique;
    struct Desktop {
        HDESK value;
        ~Desktop() {
            if (value) {
                CloseDesktop(value);
            }
        }
    } const desktop{CreateDesktopW(desktop_name.c_str(), nullptr, nullptr, 0, GENERIC_ALL, nullptr)};
    if (!desktop.value) {
        CannotStart("建立独立桌面");
    }

    const Handle job(CreateJobObjectW(nullptr, nullptr));
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags =
        JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_DIE_ON_UNHANDLED_EXCEPTION;
    // 出站限到每秒 1 字节：连接发不出去。设不上就不启动。
    JOBOBJECT_NET_RATE_CONTROL_INFORMATION network{};
    network.MaxBandwidth = 1;
    network.ControlFlags = static_cast<JOB_OBJECT_NET_RATE_CONTROL_FLAGS>(JOB_OBJECT_NET_RATE_CONTROL_ENABLE |
                                                                          JOB_OBJECT_NET_RATE_CONTROL_MAX_BANDWIDTH);
    if (!job.value ||
        !SetInformationJobObject(job.value, JobObjectExtendedLimitInformation, &limits, sizeof(limits)) ||
        !SetInformationJobObject(job.value, JobObjectNetRateControlInformation, &network, sizeof(network))) {
        CannotStart("设置限制");
    }

    const std::wstring pipe_name = L"\\\\.\\pipe\\ELinkerPack" + unique;
    const Handle read(CreateNamedPipeW(pipe_name.c_str(),
                                       PIPE_ACCESS_INBOUND | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
                                       PIPE_REJECT_REMOTE_CLIENTS, 1, 0, 65536, 0, nullptr));
    SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
    Handle write(CreateFileW(pipe_name.c_str(), GENERIC_WRITE, 0, &inherit, OPEN_EXISTING, 0, nullptr));
    const Handle ready(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!read.value || !write.value || !ready.value) {
        CannotStart("建立管道");
    }

    // 只让它继承这一个句柄（IDE 里的监听端口之类不能带过去），并且一创建就在 Job 里。
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 2, 0, &size);
    std::string storage(size, '\0');
    const auto attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
    HANDLE inherited = write.value;
    HANDLE jobs = job.value;
    if (!InitializeProcThreadAttributeList(attributes, 2, 0, &size) ||
        !UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, &inherited, sizeof(inherited),
                                   nullptr, nullptr) ||
        !UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_JOB_LIST, &jobs, sizeof(jobs), nullptr,
                                   nullptr)) {
        CannotStart("设置进程属性");
    }
    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof(startup);
    startup.StartupInfo.lpDesktop = const_cast<wchar_t*>(desktop_name.c_str());
    startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    startup.StartupInfo.hStdOutput = write.value;
    startup.StartupInfo.hStdError = write.value;
    startup.lpAttributeList = attributes;
    PROCESS_INFORMATION created{};
    const BOOL started = CreateProcessW(
        exe.c_str(), command.data(), nullptr, nullptr, TRUE,
        CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS | EXTENDED_STARTUPINFO_PRESENT, nullptr,
        options.ide_dir.c_str(), &startup.StartupInfo, &created);
    const DWORD error = GetLastError();
    DeleteProcThreadAttributeList(attributes);
    if (!started) {
        SetLastError(error);
        CannotStart("创建进程");
    }
    const Handle process(created.hProcess);
    const Handle thread(created.hThread);
    write.Close();  // 之后子进程全部退出，读端就会结束

    Run run;
    ULONGLONG deadline = GetTickCount64() + options.timeout_ms;
    bool has_result = false;
    char buffer[4096];
    for (;;) {
        OVERLAPPED overlapped{};
        overlapped.hEvent = ready.value;
        if (!ReadFile(read.value, buffer, sizeof(buffer), nullptr, &overlapped) &&
            GetLastError() != ERROR_IO_PENDING) {
            break;  // 写端都关了
        }
        const HANDLE waits[] = {ready.value, options.cancel};
        const ULONGLONG now = GetTickCount64();
        const DWORD waited = WaitForMultipleObjects(options.cancel ? 2 : 1, waits, FALSE,
                                                    now < deadline ? static_cast<DWORD>(deadline - now) : 0);
        DWORD count = 0;
        if (waited != WAIT_OBJECT_0) {
            CancelIo(read.value);
            GetOverlappedResult(read.value, &overlapped, &count, TRUE);
            run.end = waited == WAIT_OBJECT_0 + 1 ? Run::End::kCancelled : Run::End::kTimeout;
            break;
        }
        if (!GetOverlappedResult(read.value, &overlapped, &count, FALSE)) {
            break;
        }
        if (run.output.size() < kMaxOutput) {
            run.output.append(buffer, count);
        }
        if (!has_result && HasResult(run.output)) {
            has_result = true;
            deadline = std::min(deadline, GetTickCount64() + kAfterResult);
        }
    }
    if (has_result && run.end != Run::End::kCancelled) {
        run.end = Run::End::kResult;
    }
    // 读端结束时进程可能正在退出，给它一点时间，好拿到真正的退出码。
    if (run.end == Run::End::kExited) {
        WaitForSingleObject(process.value, 2000);
    }
    TerminateJobObject(job.value, 1);
    WaitForSingleObject(process.value, 5000);
    GetExitCodeProcess(process.value, &run.exit_code);
    return run;
}

// ---------------------------------------------------------------- 整理结果

// 从 prefix 开头的那一行取出后面的内容，没有返回空。
std::string LineAfter(const std::string& output, std::string_view prefix) {
    size_t at = FindLine(output, prefix);
    if (at == std::string::npos) {
        return {};
    }
    at += prefix.size();
    std::string line = output.substr(at, output.find_first_of("\r\n", at) - at);
    line.resize(std::min<size_t>(line.size(), 500));
    return ToUtf8(FromUtf8(line));  // 保证是合法的 UTF-8，才能放进 JSON
}

size_t Count(const std::string& text, std::string_view word) {
    size_t count = 0;
    for (size_t at = text.find(word); at != std::string::npos; at = text.find(word, at + word.size())) {
        ++count;
    }
    return count;
}

// 解出来的结果里引用了哪些模块和支持库。
json Dependencies(const std::wstring& directory, const std::wstring& ide_dir) {
    const json module = ParseJson(WithoutBom(ReadFileBytes(directory + L"\\project\\.module.json", 1u << 20)));
    json list = json::array();
    const auto found = module.find("dependencies");
    if (found == module.end() || !found->is_array()) {
        return list;
    }
    for (const json& each : *found) {
        const std::string name = Text(each, "name");
        if (Text(each, "kind") == "ecom") {
            const std::string path = Text(each, "path");
            list.push_back(JsonObject({{"module", name}, {"path", path}, {"exists", Exists(FromUtf8(path))}}));
        } else {
            const std::string file = Text(each, "fileName");
            list.push_back(JsonObject({{"library", name},
                                       {"file", file},
                                       {"installed", Exists(ide_dir + L"\\lib\\" + FromUtf8(file) + L".fne")}}));
        }
    }
    return list;
}

// 几处都用它，免得各种 vector 和排序各生成一份代码。
struct Entry {
    std::wstring path;
    unsigned long long value;  // 行数，或者最近用过的时间
    size_t files;              // 只有按目录汇总时用
};

// 把按 before 排在最前的 count 项依次换到开头。最多几百项里取几十项，够快。
void Front(std::vector<Entry>& entries, size_t count, bool (*before)(const Entry&, const Entry&)) {
    for (size_t i = 0; i < std::min(count, entries.size()); ++i) {
        size_t best = i;
        for (size_t j = i + 1; j < entries.size(); ++j) {
            if (before(entries[j], entries[best])) {
                best = j;
            }
        }
        std::swap(entries[i], entries[best]);
    }
}

bool Larger(const Entry& a, const Entry& b) {
    return a.value > b.value;
}

bool ByPath(const Entry& a, const Entry& b) {
    return a.path < b.path;
}

void Collect(const std::wstring& directory, const std::wstring& folder, std::vector<Entry>& files, size_t& assemblies,
             size_t& subs) {
    ForEach(directory + L"\\" + folder, [&](const WIN32_FIND_DATAW& data) {
        const std::wstring path = folder + L"\\" + data.cFileName;
        if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            Collect(directory, path, files, assemblies, subs);
            return;
        }
        const std::string text = "\n" + WithoutBom(ReadFileBytes(directory + L"\\" + path, SIZE_MAX));
        size_t lines = std::ranges::count(text, '\n') - 1;
        if (text.back() != '\n') {
            ++lines;
        }
        if (folder.starts_with(L"src") && path.ends_with(L".txt")) {
            assemblies += Count(text, "\n.程序集 ");
            subs += Count(text, "\n.子程序 ");
        }
        files.push_back({path, lines, 0});
    });
}

// 删掉只对回包有用的东西，免得 AI 照着里面的说明去改、去打包。
void Strip(const std::wstring& directory) {
    for (const wchar_t* name : {L"\\project", L"\\tool", L"\\AGENTS.md", L"\\README.md", L"\\info.json"}) {
        RemoveTree(directory + name);
    }
}

json Describe(const std::wstring& directory, const std::string& output, const std::wstring& ide_dir) {
    json result = Summarize(directory);
    result["dependencies"] = Dependencies(directory, ide_dir);

    json missing = json::array();
    Say(missing, "依赖的易模块没有展开：要看某个模块的代码，对 dependencies 里它的 path 再调用一次本工具");
    Say(missing, "支持库的接口说明没有导出：用 search_commands 查");
    if (const size_t names = Count(output, "support_command_unresolved:"); names > 0) {
        std::string list;
        for (size_t at = output.find(", library="); at != std::string::npos; at = output.find(", library=", at + 1)) {
            const size_t begin = at + 10;
            const std::string library = "、" + output.substr(begin, output.find(',', begin) - begin);
            if ((list + "、").find(library + "、") == std::string::npos) {
                list += library;
            }
        }
        list = ToUtf8(FromUtf8(list.substr(std::min<size_t>(list.size(), 3))));  // 去掉开头的顿号
        Say(missing, ("支持库没装全（" + list + "），有 " + std::to_string(names) +
                      " 处命令只能显示成 _Lib1Cmd2 这样的编号").c_str());
    }
    if (const size_t units = Count(output, "control_property_decode_failed:"); units > 0) {
        Say(missing, (std::to_string(units) +
                      " 个窗口组件的支持库专有属性没解开（类型、名称、位置、事件都在，专有属性是 Base64 原文）").c_str());
    }
    result["missing"] = std::move(missing);
    return result;
}

// 把解出来的目录换上去。旧结果被别的程序占着时不动它。
void Replace(const std::wstring& from, const std::wstring& to, const std::wstring& old) {
    const bool had = Exists(to);
    if (had && !MoveFileW(to.c_str(), old.c_str())) {
        Fail("上次解包的结果目录正被别的程序占用，换不掉：" + ToUtf8(to) + "。关掉占用它的程序再试");
    }
    if (!MoveFileW(from.c_str(), to.c_str())) {
        const DWORD error = GetLastError();
        if (had) {
            MoveFileW(old.c_str(), to.c_str());
        }
        Fail("保存解包结果失败（错误 " + std::to_string(error) + "）");
    }
}

void Touch(const std::wstring& path) {
    const Handle file(CreateFileW(path.c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                  OPEN_EXISTING, 0, nullptr));
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    if (file.value) {
        SetFileTime(file.value, nullptr, nullptr, &now);
    }
}

}  // namespace

std::wstring DefaultRoot() {
    wchar_t folder[MAX_PATH];
    const DWORD length = GetEnvironmentVariableW(L"LOCALAPPDATA", folder, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) {
        Fail("没有 LOCALAPPDATA 环境变量，不知道把结果放在哪");
    }
    return std::wstring(folder) + L"\\ELinker";
}

json Summarize(const std::wstring& directory) {
    std::vector<Entry> files;
    size_t assemblies = 0, subs = 0;
    Collect(directory, L"src", files, assemblies, subs);
    Collect(directory, L"text", files, assemblies, subs);

    json result = JsonObject({{"file_count", files.size()}, {"assemblies", assemblies}, {"subs", subs}});
    const bool many = files.size() > kMaxListed;
    if (many) {
        std::vector<Entry> folders;
        for (const Entry& file : files) {
            const std::wstring path = file.path.substr(0, file.path.rfind(L'\\'));
            size_t at = 0;
            while (at < folders.size() && folders[at].path != path) {
                ++at;
            }
            if (at == folders.size()) {
                folders.push_back({path, 0, 0});
            }
            ++folders[at].files;
            folders[at].value += file.value;
        }
        json list = json::array();
        for (const Entry& folder : folders) {
            list.push_back(JsonObject(
                {{"folder", ToUtf8(folder.path)}, {"files", folder.files}, {"lines", folder.value}}));
        }
        result["folders"] = std::move(list);
    }
    // 文件多时只列最大的几个，否则按名称全列。
    const size_t shown = many ? kListedLargest : files.size();
    Front(files, shown, many ? Larger : ByPath);
    json list = json::array();
    for (size_t i = 0; i < shown; ++i) {
        list.push_back(JsonObject({{"path", ToUtf8(files[i].path)}, {"lines", files[i].value}}));
    }
    result[many ? "largest_files" : "files"] = std::move(list);
    return result;
}

void Prune(const std::wstring& external, size_t keep) {
    std::vector<Entry> found;  // value 为 0 的是上次没清干净的临时目录，否则是结果最近用过的时间
    ForEach(external, [&](const WIN32_FIND_DATAW& data) {
        const std::wstring path = external + L"\\" + data.cFileName;
        WIN32_FILE_ATTRIBUTE_DATA marker;
        if (std::wstring_view(data.cFileName).starts_with(L".tmp")) {
            found.push_back({path, 0, 0});
        } else if (GetFileAttributesExW((path + kMarker).c_str(), GetFileExInfoStandard, &marker)) {
            // 只删我们放了标记的目录，用户自己放进来的不碰。
            found.push_back(
                {path, Value(marker.ftLastWriteTime.dwHighDateTime, marker.ftLastWriteTime.dwLowDateTime), 0});
        }
    });
    Front(found, found.size(), Larger);  // 新的在前，临时目录在最后
    for (size_t i = 0; i < found.size(); ++i) {
        if (found[i].value == 0) {
            RemoveTree(found[i].path);
        } else if (i >= keep) {
            DeleteFileW((found[i].path + kMarker).c_str());
            RemoveTree(found[i].path);
        }
    }
}

json Open(const std::wstring& file, const Options& options) {
    // ---- 先查路径和文件头，这些不用启动任何程序
    const bool absolute = file.size() > 2 && ((file[1] == L':' && (file[2] == L'\\' || file[2] == L'/')) ||
                                              (file[0] == L'\\' && file[1] == L'\\'));
    if (!absolute || file.find(L'"') != std::wstring::npos) {
        Fail("file_path 要写完整路径，例如 D:\\旧工程\\示例.e");
    }
    std::wstring path(32768, L'\0');
    path.resize(GetFullPathNameW(file.c_str(), static_cast<DWORD>(path.size()), path.data(), nullptr));
    const bool module = path.size() > 3 && _wcsicmp(path.c_str() + path.size() - 3, L".ec") == 0;
    if (!module && !(path.size() > 2 && _wcsicmp(path.c_str() + path.size() - 2, L".e") == 0)) {
        Fail("只能打开易语言源文件（.e）和易模块（.ec）");
    }
    WIN32_FILE_ATTRIBUTE_DATA info;
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &info) ||
        (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
        Fail("没有这个文件：" + ToUtf8(path));
    }
    const unsigned long long size = Value(info.nFileSizeHigh, info.nFileSizeLow);
    if (size > kMaxSource) {
        Fail("文件超过 200 MB，不解包");
    }
    const std::string head = ReadFileBytes(path, 8);
    if (head.starts_with("WTLE")) {
        Fail("这个文件设了密码，打不开。请让用户在易语言里输入密码打开，另存一份不带密码的再试");
    }
    if (head != "CNWTEPRG") {
        Fail(head.empty() ? "读不了这个文件，可能是空文件、没有权限或正被别的程序独占"
                                     : "这不是易语言源文件或易模块（文件头不对），也可能已经损坏");
    }

    // ---- 同一时间只跑一个
    const Handle mutex(CreateMutexW(nullptr, FALSE, L"Local\\ELinker.ExternalCode"));
    const DWORD owned = mutex.value ? WaitForSingleObject(mutex.value, 0) : WAIT_FAILED;
    if (owned != WAIT_OBJECT_0 && owned != WAIT_ABANDONED) {
        Fail("另一个解包正在进行，等它结束（最多 " + std::to_string(options.timeout_ms / 1000) +
                        " 秒）再试。这次没有解包");
    }
    const struct Release {
        HANDLE mutex;
        ~Release() { ReleaseMutex(mutex); }
    } release{mutex.value};

    // ---- 结果目录：文件名加路径的短哈希
    const size_t slash = path.rfind(L'\\');
    std::wstring stem = path.substr(slash + 1, path.rfind(L'.') - slash - 1).substr(0, 40);
    while (!stem.empty() && (stem.back() == L' ' || stem.back() == L'.')) {
        stem.pop_back();
    }
    std::wstring key = path;
    CharLowerBuffW(key.data(), static_cast<DWORD>(key.size()));
    CreateDirectoryW(options.root.c_str(), nullptr);
    const std::wstring external = options.root + L"\\external";
    CreateDirectoryW(external.c_str(), nullptr);
    const std::wstring target = external + L"\\" + stem + L"-" + FromUtf8(HashText(ToUtf8(key)).substr(0, 8));

    // ---- 源文件没变就用已有的
    const std::string stamp =
        std::to_string(size) + "/" +
        std::to_string(Value(info.ftLastWriteTime.dwHighDateTime, info.ftLastWriteTime.dwLowDateTime));
    const json saved = ParseJson(ReadFileBytes(target + kMarker, 4u << 20));
    const auto previous = saved.find("result");
    if (previous != saved.end() && Text(saved, "stamp") == stamp && Text(saved, "ide") == ToUtf8(options.ide_dir) &&
        Text(saved, "sha256") == HashFile(path)) {
        Touch(target + kMarker);
        json result = *previous;
        result["cached"] = true;
        return result;
    }

    // ---- e-packager 在不在、是不是固定的那个版本
    const std::wstring packager = options.root + L"\\tools\\e-packager.exe";
    const std::string install =
        "请让用户下载 e-packager v1.2.32 的发布包（https://github.com/aiqinxuancai/e-packager/releases/tag/v1.2.32 的 "
        "e-packager-v1.2.32-windows-win32.zip），关闭易语言后运行 ELinker 的 scripts\\install.ps1 -Packager <zip 的路径>。"
        "ELinker 不联网下载";
    if (!Exists(packager)) {
        Fail("没有安装 e-packager，这个工具要靠它解包。" + install);
    }
    // 核对到启动完为止，不让别人改这个文件。
    const Handle locked(CreateFileW(packager.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr));
    if (!locked.value || HashFile(packager) != options.packager_sha256) {
        Fail(ToUtf8(packager) + " 不是核对过的 v1.2.32（SHA-256 不符），没有运行它。" + install);
    }

    // ---- 复制一份再解：IDE 开着的文件也能读，路径里有 GBK 以外的字符也不受影响
    const std::wstring temp = external + L"\\.tmp";
    RemoveTree(temp);
    const struct Cleanup {
        const std::wstring& temp;
        ~Cleanup() { RemoveTree(temp); }
    } cleanup{temp};
    const std::wstring copy = temp + (module ? L"\\in.ec" : L"\\in.e");
    if (!CreateDirectoryW(temp.c_str(), nullptr) || !CopyFileW(path.c_str(), copy.c_str(), FALSE)) {
        Fail("复制源文件失败（错误 " + std::to_string(GetLastError()) + "）。没有解包");
    }
    SetFileAttributesW(copy.c_str(), FILE_ATTRIBUTE_NORMAL);
    const std::string hash = HashFile(copy);

    // e-packager 会在工作目录写两个日志。原来没有的，用完删掉，不在 IDE 目录里留东西。
    struct Logs {
        std::wstring added[2];  // 原来就有的留空
        ~Logs() {
            for (const std::wstring& log : added) {
                DeleteFileW(log.c_str());
            }
        }
    } logs;
    const wchar_t* const names[2] = {L"\\e-packager.log", L"\\e2txt_trace.log"};
    for (size_t i = 0; i < 2; ++i) {
        if (!Exists(options.ide_dir + names[i])) {
            logs.added[i] = options.ide_dir + names[i];
        }
    }

    // --main-only：不展开依赖模块、不导出支持库接口；--no-tool-output：不把自己复制到结果里。
    // --e-dir：只从这个 IDE 的 lib 加载支持库。不加载的话命令名全是编号，代码没法看。
    // --no-tool-output 要放在最后：它会把后面的一个参数当成自己的值吞掉。
    const std::wstring output = temp + L"\\out";
    const Run run = Launch(packager,
                           L"\"" + packager + L"\" unpack \"" + copy + L"\" \"" + output + L"\" --e-dir \"" +
                               options.ide_dir + L"\" --main-only --no-tool-output",
                           options);
    if (run.end == Run::End::kCancelled) {
        Fail("ELinker 正在停止服务，解包已中止");
    }
    if (run.end == Run::End::kTimeout) {
        Fail("解包超过 " + std::to_string(options.timeout_ms / 1000) +
                        " 秒，已中止并结束 e-packager。文件可能损坏，或某个支持库卡住了");
    }
    if (const std::string failed = LineAfter(run.output, "unpack failed: "); !failed.empty()) {
        Fail(failed.find("password") != std::string::npos
                            ? "这个文件设了密码，打不开。请让用户另存一份不带密码的再试"
                            : "解包失败，文件可能损坏或是不支持的版本。e-packager 报告：" + failed);
    }
    if (run.end != Run::End::kResult || !Exists(output + L"\\src")) {
        const std::string fatal = LineAfter(run.output, "fatal: ") + LineAfter(run.output, "e_language_directory_invalid: ");
        char code[16];
        sprintf_s(code, "0x%lX", run.exit_code);
        Fail(std::string("解包失败，文件可能损坏。e-packager 异常退出（退出码 ") + code + "）" +
                        (fatal.empty() ? "" : "：" + fatal));
    }

    json result = Describe(output, run.output, options.ide_dir);
    Strip(output);
    Merge(result, {{"source", ToUtf8(path)},
                   {"kind", module ? "ec" : "e"},
                   {"output_dir", ToUtf8(target)},
                   {"cached", false},
                   {"next",
                    "用你自己的文件搜索和读文件工具看 output_dir 里的内容：src\\*.txt 是代码（全局变量、数据类型、DLL 声明、"
                    "常量在 src 下以点开头的文件里），src\\*.xml 是窗口界面，text\\ 是长文本常量。找子程序就在 src 里搜"
                    "“.子程序 名称”。这是只读的参考副本，改它不影响任何工程。"}});
    const json marker = JsonObject(
        {{"stamp", stamp}, {"sha256", hash}, {"ide", ToUtf8(options.ide_dir)}, {"result", result}});
    if (!WriteFileBytes(output + kMarker, marker.dump())) {
        Fail("保存解包结果失败，磁盘可能满了");
    }
    Replace(output, target, temp + L"\\old");
    Prune(external, kKeep);
    return result;
}

}  // namespace external_code
