#include "export_files.h"

#include <windows.h>

#include <algorithm>
#include <cwchar>
#include <map>
#include <optional>
#include <system_error>

#include <nlohmann/json.hpp>

#include "app_data.h"
#include "text.h"

using nlohmann::json;
namespace fs = std::filesystem;

namespace export_files {
namespace {

constexpr std::size_t kMaxStem = 100;  // 字符数，给扩展名和文件夹路径留出余地
// 目标文件夹自己按普通路径创建和查看，CreateDirectoryW 最多接受这么多字；里面的文件按长路径写，不受它限制。
constexpr std::size_t kMaxFolder = 247;
constexpr char kTool[] = "ELinker export_project";
constexpr wchar_t kTemp[] = L".elinker-tmp";
constexpr const char* kFolders[] = {"代码", "窗口", "图片", "声音", "模块"};
constexpr const char* kRootFiles[] = {"全局变量.txt", "数据类型.txt", "DLL命令.txt", "常量.txt", "引用.txt"};

std::wstring Fold(std::wstring text) {
    CharLowerW(text.data());
    return text;
}

std::wstring Fold(std::string_view text) {
    return Fold(FromUtf8(text));
}

bool Forbidden(wchar_t c) {
    return c < 0x20 || std::wstring_view(L"<>:\"/\\|?*").find(c) != std::wstring_view::npos;
}

// CON、NUL 这些设备名，后面带扩展名也一样。
bool Reserved(const std::wstring& name) {
    std::wstring base = Fold(name.substr(0, name.find(L'.')));
    while (base.ends_with(L' ')) {
        base.pop_back();
    }
    if (base == L"con" || base == L"prn" || base == L"aux" || base == L"nul" || base == L"conin$" || base == L"conout$") {
        return true;
    }
    return base.size() == 4 && (base.starts_with(L"com") || base.starts_with(L"lpt")) &&
           ((base[3] >= L'0' && base[3] <= L'9') || base[3] == L'\xB9' || base[3] == L'\xB2' || base[3] == L'\xB3');
}

bool SafeComponent(const std::wstring& name) {
    return !name.empty() && name.size() <= 200 && !name.ends_with(L'.') && !name.ends_with(L' ') &&
           std::ranges::none_of(name, Forbidden) && !Reserved(name);
}

std::wstring Hash(std::wstring_view text) {
    std::uint32_t hash = 2166136261u;
    for (const wchar_t c : text) {
        hash = (hash ^ c) * 16777619u;
    }
    wchar_t digits[10];
    swprintf_s(digits, L"~%08x", hash);
    return digits;
}

// 清单里的路径只能是我们自己会写的那几种位置。
bool Allowed(const std::string& path) {
    if (std::ranges::find(kRootFiles, path) != std::end(kRootFiles)) {
        return true;
    }
    const std::size_t slash = path.find('/');
    return slash != std::string::npos && std::ranges::find(kFolders, path.substr(0, slash)) != std::end(kFolders) &&
           SafeComponent(FromUtf8(std::string_view(path).substr(slash + 1)));
}

std::string Folder(const std::string& path) {
    const std::size_t slash = path.find('/');
    return slash == std::string::npos ? std::string() : path.substr(0, slash);
}

DWORD Attributes(const fs::path& path) {
    return GetFileAttributesW(path.c_str());
}

bool IsLink(DWORD attributes) {
    return attributes != INVALID_FILE_ATTRIBUTES && attributes & FILE_ATTRIBUTE_REPARSE_POINT;
}

std::string Failure(const std::string& what, const std::string& path) {
    const DWORD error = GetLastError();
    const char* why = error == ERROR_DISK_FULL || error == ERROR_HANDLE_DISK_FULL ? "磁盘已满"
                      : error == ERROR_ACCESS_DENIED                              ? "没有权限，或者文件是只读的"
                      : error == ERROR_SHARING_VIOLATION                          ? "文件正被别的程序占用"
                                                                                  : nullptr;
    return what + "“" + path + "”失败：" + (why ? why : "系统错误 " + std::to_string(error));
}

bool Same(const fs::path& path, std::string_view data) {
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return false;
    }
    LARGE_INTEGER size{};
    bool same = GetFileSizeEx(file, &size) && static_cast<std::uint64_t>(size.QuadPart) == data.size();
    char block[16 * 1024];
    while (same && !data.empty()) {
        DWORD count = 0;
        same = ReadFile(file, block, static_cast<DWORD>(std::min(data.size(), sizeof(block))), &count, nullptr) && count &&
               data.substr(0, count) == std::string_view(block, count);
        data.remove_prefix(same ? count : 0);
    }
    CloseHandle(file);
    return same;
}

// 杀毒软件不让写这一个文件，别的不受影响。
struct Blocked {};

bool Virus(DWORD error) {
    return error == ERROR_VIRUS_INFECTED || error == ERROR_VIRUS_DELETED;
}

// 先写临时文件再改名，目标文件要么是旧的，要么是完整的新内容。
void Replace(const fs::path& path, std::string_view data, const std::string& shown) {
    fs::path temp = path;
    temp += kTemp;
    DeleteFileW(temp.c_str());  // 上次中途退出时留下的
    const HANDLE file = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        if (Virus(GetLastError())) {
            throw Blocked();
        }
        throw Problem(Failure("创建", shown));
    }
    DWORD count = 0;
    const bool written = WriteFile(file, data.data(), static_cast<DWORD>(data.size()), &count, nullptr) && count == data.size();
    const DWORD error = written ? 0 : GetLastError();
    CloseHandle(file);
    DWORD why = error;
    // 杀毒软件会在文件刚关上时打开它扫描，这时改名会被拒绝，过一会儿就好。
    for (int attempt = 0; written; ++attempt) {
        if (MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            return;
        }
        why = GetLastError();
        const DWORD attributes = Attributes(path);
        const bool read_only = attributes != INVALID_FILE_ATTRIBUTES && attributes & FILE_ATTRIBUTE_READONLY;
        if (attempt == 40 || read_only || (why != ERROR_ACCESS_DENIED && why != ERROR_SHARING_VIOLATION)) {
            break;
        }
        Sleep(50);
    }
    // 临时文件自己不见了，是被杀毒软件删掉的。
    const bool removed = written && Attributes(temp) == INVALID_FILE_ATTRIBUTES && GetLastError() == ERROR_FILE_NOT_FOUND;
    DeleteFileW(temp.c_str());
    if (removed || Virus(why)) {
        throw Blocked();
    }
    SetLastError(why);
    throw Problem(Failure("写入", shown));
}

struct Entry {
    std::string path;
    std::string name;
};
using Entries = std::map<std::wstring, Entry>;  // 按小写路径

std::string Manifest(const Project& project, const Entries& entries) {
    json files = json::array();
    for (const auto& [key, entry] : entries) {
        json each = {{"path", entry.path}};
        if (!entry.name.empty()) {
            each["name"] = entry.name;
        }
        files.push_back(std::move(each));
    }
    json owner = json::object();
    if (project.path_hash.empty()) {
        owner["session"] = project.session;
    } else {
        owner["path_sha256"] = project.path_hash;
    }
    return json{{"tool", kTool}, {"version", 1}, {"project", std::move(owner)}, {"files", std::move(files)}}.dump(
               1, ' ', false, json::error_handler_t::replace) +
           "\n";
}

// 读清单并核对它属于这个工程、里面的路径都可信。
Entries Load(const fs::path& path, const Project& project) {
    const std::string bytes = ReadFileBytes(path.wstring(), 8 << 20);
    const json manifest = json::parse(bytes, nullptr, false);
    const auto text = [](const json& object, const char* key) {
        const auto found = object.is_object() ? object.find(key) : object.end();
        return found != object.end() && found->is_string() ? found->get<std::string>() : std::string();
    };
    if (!manifest.is_object() || text(manifest, "tool") != kTool || !manifest.contains("files") ||
        !manifest["files"].is_array() || !manifest.contains("project")) {
        throw Problem(std::string("文件夹里的 ") + kManifest + " 不是完整的导出清单，没有写任何文件。请换一个文件夹");
    }
    const std::string path_hash = text(manifest["project"], "path_sha256");
    const std::string session = text(manifest["project"], "session");
    if (!(!path_hash.empty() && path_hash == project.path_hash) && !(!session.empty() && session == project.session)) {
        throw Problem("文件夹里是另一个工程的导出（或者是没保存过的工程以前的导出，无法确认是同一个），没有写任何文件。"
                      "请换一个文件夹");
    }
    Entries entries;
    for (const json& each : manifest["files"]) {
        const std::string file = text(each, "path");
        if (!Allowed(file)) {
            throw Problem("清单里有不该出现的路径“" + file + "”，可能被改过，没有写任何文件。请换一个文件夹");
        }
        entries[Fold(file)] = {file, text(each, "name")};
    }
    return entries;
}

// 文件夹里除了写清单留下的临时文件，有没有别的东西。
bool Empty(const fs::path& folder) {
    std::error_code error;
    for (fs::directory_iterator it(folder, error), end; !error && it != end; it.increment(error)) {
        if (it->path().filename() != std::wstring(FromUtf8(kManifest)) + kTemp) {
            return false;
        }
    }
    if (error) {
        throw Problem("读不了目标文件夹，请检查权限");
    }
    return true;
}

}  // namespace

std::string Names::Add(std::string_view dir, std::string_view name, std::string_view extension) {
    const std::wstring original = FromUtf8(name);
    std::wstring stem = original;
    std::ranges::replace_if(stem, Forbidden, L'_');
    if (stem.size() > kMaxStem) {
        const bool high = stem[kMaxStem - 1] >= 0xD800 && stem[kMaxStem - 1] < 0xDC00;  // 不拆开代理对
        stem.resize(kMaxStem - high);
    }
    while (stem.ends_with(L'.') || stem.ends_with(L' ')) {
        stem.pop_back();
    }
    if (Reserved(stem)) {
        stem.insert(0, 1, L'_');
    }
    if (stem != original || stem.empty()) {
        stem += Hash(original);
    }
    const std::wstring prefix = dir.empty() ? std::wstring() : FromUtf8(dir) + L"/";
    const std::wstring tail = FromUtf8(extension);
    std::wstring path = prefix + stem + tail;
    for (int i = 2; !used_.insert(Fold(path)).second; ++i) {
        path = prefix + stem + L"~" + std::to_wstring(i) + tail;
    }
    return ToUtf8(path);
}

void Write(const fs::path& folder, const Project& project, const std::vector<File>& files,
           const std::set<std::string>& keep, FunctionRef<void()> checkpoint, Summary& summary) {
    if (!folder.is_absolute()) {
        throw Problem("folder_path 要写完整路径");
    }
    const std::string shown = ToUtf8(folder.wstring());
    fs::path root = folder.lexically_normal();
    root.make_preferred();
    // 末尾的空格和点会被系统悄悄去掉，建出来的和要写的不是同一个地方。
    for (const fs::path& part : folder.relative_path()) {
        const std::wstring& name = part.native();
        if (name != L"." && name != L".." && (name.ends_with(L' ') || name.ends_with(L'.'))) {
            throw Problem("folder_path 里的“" + ToUtf8(name) + "”末尾有空格或点，Windows 不支持，请去掉后再导出");
        }
    }
    // 长路径要带前缀。
    const std::wstring& plain = root.native();
    if (!plain.starts_with(L"\\\\?\\")) {
        const std::size_t length = plain.size() - plain.ends_with(L'\\');
        if (length > kMaxFolder) {
            throw Problem("folder_path 太长：" + std::to_string(length) + " 字，最多 " + std::to_string(kMaxFolder) +
                          " 字，请换一个短一些的文件夹");
        }
        root = plain.starts_with(L"\\\\") ? L"\\\\?\\UNC" + plain.substr(1) : L"\\\\?\\" + plain;
    }
    const auto full = [&](const std::string& path) {
        fs::path result = root / FromUtf8(path);
        result.make_preferred();
        return result;
    };

    const DWORD existing = Attributes(folder);
    const fs::path manifest = full(kManifest);
    Entries old;
    if (existing != INVALID_FILE_ATTRIBUTES) {
        if (!(existing & FILE_ATTRIBUTE_DIRECTORY)) {
            throw Problem("“" + shown + "”是一个文件，不是文件夹");
        }
        const DWORD attributes = Attributes(manifest);
        if (attributes != INVALID_FILE_ATTRIBUTES) {
            if (attributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) {
                throw Problem(std::string(kManifest) + " 是链接或文件夹，没有写任何文件。请换一个文件夹");
            }
            old = Load(manifest, project);
        } else if (!Empty(folder)) {
            throw Problem("文件夹不是空的，里面也没有以前导出的清单（" + std::string(kManifest) +
                          "），为免覆盖你的文件，没有写任何文件。请给一个空文件夹或不存在的路径");
        }
    }

    Entries planned;
    for (const File& file : files) {
        planned[Fold(file.path)] = {file.path, file.name};
    }
    // 子目录和要动的文件不能是链接，否则会写到或删到文件夹外面。
    const auto check_links = [&](const Entries& entries) {
        for (const auto& [key, entry] : entries) {
            const std::string dir = Folder(entry.path);
            if ((!dir.empty() && IsLink(Attributes(full(dir)))) || IsLink(Attributes(full(entry.path)))) {
                throw Problem("“" + entry.path + "”或它所在的目录是链接，可能指到文件夹外面，没有写任何文件");
            }
        }
    };
    check_links(old);
    check_links(planned);
    for (const auto& [key, entry] : planned) {
        const std::string dir = Folder(entry.path);
        const DWORD parent = dir.empty() ? INVALID_FILE_ATTRIBUTES : Attributes(full(dir));
        if (parent != INVALID_FILE_ATTRIBUTES && !(parent & FILE_ATTRIBUTE_DIRECTORY)) {
            throw Problem("要建目录“" + dir + "”的位置已有一个文件，没有写任何文件");
        }
        const DWORD attributes = Attributes(full(entry.path));
        if (attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY || !old.contains(key))) {
            throw Problem("要写的“" + entry.path + "”已经存在，但不是以前导出的，为免覆盖你的文件，没有写任何文件。"
                          "请把它移走，或换一个文件夹");
        }
    }

    std::error_code error;
    fs::create_directories(folder, error);
    if (error) {
        SetLastError(static_cast<DWORD>(error.value()));
        throw Problem(Failure("创建文件夹", shown));
    }
    std::string saved = ReadFileBytes(manifest.wstring(), 8 << 20);
    const auto save = [&](const Entries& entries) {
        std::string text = Manifest(project, entries);
        if (text != saved) {
            try {
                Replace(manifest, text, kManifest);
            } catch (const Blocked&) {
                throw Problem("杀毒软件拦下了清单文件，导出中止。请换一个文件夹");
            }
            saved = std::move(text);
        }
    };
    // 动手之前先把要写的全部记进清单，中途失败时下次仍然认得这些文件。
    Entries all = old;
    all.insert(planned.begin(), planned.end());
    save(all);

    Entries result;
    std::set<std::string> broken = keep;
    int count = 0;
    for (const File& file : files) {
        const std::wstring key = Fold(file.path);
        const auto before = old.find(key);
        const auto unreadable = [&] {
            broken.insert(Folder(file.path));
            if (before != old.end()) {
                result[key] = before->second;
            }
        };
        if (file.unreadable) {
            unreadable();
            continue;
        }
        if (++count % 32 == 0) {
            checkpoint();
        }
        std::string loaded;
        if (file.load) {
            try {
                loaded = file.load();
            } catch (const Unreadable& problem) {
                summary.failed.emplace_back(file.path, problem.what());
                unreadable();
                continue;
            }
        }
        const std::string& data = file.load ? loaded : file.text;
        const fs::path path = full(file.path);
        const std::string dir = Folder(file.path);
        if (!dir.empty() && !CreateDirectoryW(full(dir).c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) {
            throw Problem(Failure("创建目录", dir));
        }
        const bool exists = Attributes(path) != INVALID_FILE_ATTRIBUTES;
        if (exists && before != old.end() && before->second.path != file.path) {
            MoveFileExW(full(before->second.path).c_str(), path.c_str(), 0);  // 只有大小写变了
        }
        if (exists && Same(path, data)) {
            ++summary.unchanged;
        } else {
            try {
                Replace(path, data, file.path);
            } catch (const Blocked&) {
                summary.failed.emplace_back(file.path, "杀毒软件拦下了这个文件，没有写出");
                unreadable();
                continue;
            }
            ++(exists ? summary.updated : summary.added);
        }
        result[key] = {file.path, file.name};
        summary.total_bytes += data.size();
    }

    std::set<std::string> emptied;
    for (const auto& [key, entry] : old) {
        if (result.contains(key)) {
            continue;
        }
        const std::string dir = Folder(entry.path);
        if (broken.contains(dir)) {
            result[key] = entry;
            continue;
        }
        fs::path temp = full(entry.path);
        temp += kTemp;
        DeleteFileW(temp.c_str());
        const DWORD attributes = Attributes(full(entry.path));
        if (attributes == INVALID_FILE_ATTRIBUTES || attributes & FILE_ATTRIBUTE_DIRECTORY) {
            continue;
        }
        if (DeleteFileW(full(entry.path).c_str())) {
            ++summary.removed;
            if (!dir.empty()) {
                emptied.insert(dir);
            }
        } else {
            summary.failed.emplace_back(entry.path, Failure("删除", entry.path));
            result[key] = entry;
        }
    }
    for (const std::string& dir : emptied) {
        RemoveDirectoryW(full(dir).c_str());  // 只有空目录删得掉
    }
    save(result);
}

}  // namespace export_files
