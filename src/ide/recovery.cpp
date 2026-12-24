#include "ide/recovery.h"

#include <algorithm>
#include <cstdio>
#include <iterator>
#include <map>
#include <mutex>
#include <optional>
#include <ranges>
#include <set>
#include <system_error>

#include "export_files.h"
#include "hash.h"
#include "ide/code_text.h"
#include "ide/gbk.h"
#include "text.h"

namespace fs = std::filesystem;

namespace recovery {
namespace {

using Clock = std::chrono::steady_clock;

constexpr wchar_t kCopyEnding[] = L"（恢复用）";
constexpr wchar_t kSaveEnding[] = L"（保存前）";
constexpr wchar_t kFolderEnding[] = L"（改过的代码）";
constexpr wchar_t kNoteEnding[] = L"（出错说明）";
constexpr wchar_t kGuide[] = L"说明.txt";

constexpr std::wstring_view kStamp = L"00000000-000000-000 ";  // 名称开头的时间，0 代表一个数字
constexpr std::size_t kLongestName = 60;

// 换副本最多占用这么小一部分时间：花了 0.6 秒，就至少隔 2 分钟。
constexpr int kIntervals = 200;
// 有的改动代码文件里没有，只能靠副本，换得勤一些。
constexpr int kShortIntervals = 50;

// ---------------------------------------------------------------- 文件

bool Exists(const fs::path& path) {
    return !path.empty() && GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
}

std::string Why(DWORD error, const fs::path& path) {
    if (path.native().size() >= MAX_PATH) {
        return "路径太长";
    }
    switch (error) {
        case ERROR_DISK_FULL:
        case ERROR_HANDLE_DISK_FULL: return "磁盘满了";
        case ERROR_ACCESS_DENIED:
        case ERROR_SHARING_VIOLATION:
        case ERROR_VIRUS_INFECTED:
        case ERROR_VIRUS_DELETED: return "备份文件夹里的文件写不了，可能没有权限，或者被杀毒软件拦住了";
        case ERROR_PATH_NOT_FOUND: return "备份文件夹不见了";
        default: return "系统错误 " + std::to_string(error);
    }
}

// 杀毒软件会在文件刚关上时打开它扫描，这时改名会被拒绝，过一会儿就好。
DWORD Move(const fs::path& from, const fs::path& to, DWORD flags) {
    for (int attempt = 0;; ++attempt) {
        if (MoveFileExW(from.c_str(), to.c_str(), flags)) {
            return 0;
        }
        const DWORD error = GetLastError();
        if (attempt == 20 || (error != ERROR_ACCESS_DENIED && error != ERROR_SHARING_VIOLATION)) {
            return error;
        }
        Sleep(25);
    }
}

// 返回错误码，0 表示全部写进去了。
DWORD WriteWhole(const fs::path& path, DWORD disposition, std::string_view first, std::string_view second = {}) {
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, disposition, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return GetLastError();
    }
    DWORD error = 0;
    for (const std::string_view part : {first, second}) {
        DWORD count = 0;
        if (error == 0 && !WriteFile(file, part.data(), static_cast<DWORD>(part.size()), &count, nullptr)) {
            error = GetLastError();
        } else if (error == 0 && count != part.size()) {
            error = ERROR_DISK_FULL;
        }
    }
    LARGE_INTEGER size{};
    if (error == 0 && (!GetFileSizeEx(file, &size) || static_cast<std::uint64_t>(size.QuadPart) != first.size() + second.size())) {
        error = ERROR_WRITE_FAULT;
    }
    CloseHandle(file);
    return error;
}

// 写好再换上去：中途断电或者 IDE 退出时，上一次写的还在。返回错误码。
DWORD Replace(const fs::path& file, const std::string& text) {
    const fs::path temporary = file.wstring() + L".tmp";
    DWORD error = WriteWhole(temporary, CREATE_ALWAYS, text);
    if (error == 0) {
        error = Move(temporary, file, MOVEFILE_REPLACE_EXISTING);
    }
    if (error != 0) {
        DeleteFileW(temporary.c_str());
    }
    return error;
}

// 旧系统的记事本只认 \r\n。
std::string WithReturns(std::string_view text) {
    std::string lines;
    for (const char c : text) {
        lines.append(c == '\n' ? "\r\n" : std::string_view(&c, 1));
    }
    return lines;
}

// 有人占着，见 Hold。
bool InUse(const fs::path& path) {
    const HANDLE file = CreateFileW(path.c_str(), DELETE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                    OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return GetLastError() != ERROR_FILE_NOT_FOUND;
    }
    CloseHandle(file);
    return false;
}

bool HasStamp(std::wstring_view name) {
    return name.size() > kStamp.size() && std::ranges::equal(name.substr(0, kStamp.size()), kStamp, [](wchar_t c, wchar_t want) {
               return want == L'0' ? c >= L'0' && c <= L'9' : c == want;
           });
}

std::wstring Stamp() {
    SYSTEMTIME now;
    GetLocalTime(&now);
    wchar_t text[32];
    swprintf_s(text, L"%04u%02u%02u-%02u%02u%02u-%03u", now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond,
               now.wMilliseconds);
    return text;
}

std::string Format(const SYSTEMTIME& time) {
    char text[32];
    std::snprintf(text, sizeof(text), "%04u-%02u-%02u %02u:%02u:%02u", time.wYear, time.wMonth, time.wDay, time.wHour,
                  time.wMinute, time.wSecond);
    return text;
}

// 文件最后一次写入的时间和大小，没有这个文件时都是 0。
struct FileMark {
    std::uint64_t written = 0;
    std::uint64_t size = 0;
    bool operator==(const FileMark&) const = default;
};

FileMark MarkOf(const fs::path& file) {
    WIN32_FILE_ATTRIBUTE_DATA info{};
    if (file.empty() || !GetFileAttributesExW(file.c_str(), GetFileExInfoStandard, &info)) {
        return {};
    }
    const auto join = [](DWORD high, DWORD low) { return static_cast<std::uint64_t>(high) << 32 | low; };
    return {join(info.ftLastWriteTime.dwHighDateTime, info.ftLastWriteTime.dwLowDateTime), join(info.nFileSizeHigh, info.nFileSizeLow)};
}

SYSTEMTIME ToLocal(std::uint64_t time) {
    const FILETIME file_time{static_cast<DWORD>(time), static_cast<DWORD>(time >> 32)};
    SYSTEMTIME utc{};
    SYSTEMTIME local{};
    FileTimeToSystemTime(&file_time, &utc);
    SystemTimeToTzSpecificLocalTime(nullptr, &utc, &local);
    return local;
}

// 晚一秒。
std::string NextSecond(const std::string& text) {
    SYSTEMTIME time{};
    FILETIME ticks{};
    if (sscanf_s(text.c_str(), "%4hu-%2hu-%2hu %2hu:%2hu:%2hu", &time.wYear, &time.wMonth, &time.wDay, &time.wHour, &time.wMinute,
                 &time.wSecond) != 6 ||
        !SystemTimeToFileTime(&time, &ticks)) {
        return text;
    }
    ULARGE_INTEGER next{.u = {ticks.dwLowDateTime, ticks.dwHighDateTime}};
    next.QuadPart += 10'000'000;
    ticks = {next.LowPart, next.HighPart};
    FileTimeToSystemTime(&ticks, &time);
    return Format(time);
}

// 清理时各留几份。出过错、已经告诉用户的单独算，免得很快被后来的挤掉。
enum { kFirsts, kRecoveries, kSaves, kTold, kKinds };
constexpr std::size_t kKept[kKinds] = {10, 5, 10, 5};

struct Group {
    std::vector<fs::path> paths;  // .e 在最前面
    int kind = kRecoveries;
};

// 存在期间，别的易语言不能起名。系统时间要十几毫秒才变一次，几个一起写时很容易取到同一个时间。
class Naming {
public:
    Naming() : mutex_(CreateMutexW(nullptr, FALSE, L"Local\\ELinkerBackupNames")) {
        const DWORD waited = mutex_ ? WaitForSingleObject(mutex_, 5000) : WAIT_FAILED;
        owned_ = waited == WAIT_OBJECT_0 || waited == WAIT_ABANDONED;
    }
    ~Naming() {
        if (owned_) {
            ReleaseMutex(mutex_);
        }
        if (mutex_) {
            CloseHandle(mutex_);
        }
    }
    Naming(const Naming&) = delete;
    Naming& operator=(const Naming&) = delete;

private:
    const HANDLE mutex_;
    bool owned_ = false;
};

// ---------------------------------------------------------------- 现在的一组

struct Saved {
    std::string copied_name;  // 副本里叫什么，空表示副本里没有
    std::string copied;       // 副本里的文字的 SHA-256，不知道时为空
    std::string name;         // 现在叫什么
    std::string note;
    bool has_text = false;
    std::string on_disk;      // 已经写成文件的文字的 SHA-256，没有文件时为空
    fs::path file;
    std::string changed;      // 文字最近一次变化的时间
    std::string moved;        // 最近一次新建、改名或删掉的时间。和上面分开记，存盘以前改的名才不会因为后来改了文字又改一遍
    bool gone = false;        // 副本里有，后来删掉了
};

// 写副本以后，工程自己的文件变过没有。
enum class Source {
    kSame,
    kSaved,    // 在这个易语言里存过盘
    kUnknown,  // 变过，看不出是谁改的
};

struct State {
    std::optional<Copy> copy;
    Backup first;            // 换过副本以后，打开工程后的第一份备份
    std::string first_time;
    Source source = Source::kSame;
    FileMark source_mark;      // 上次看到工程自己的文件是什么样子
    std::string saved_after;   // 它最近一次变化以前，已经记到了什么时候：到这时为止的改动，存盘时都已经在工程里
    std::string latest;        // 最近一次记下改动的时间
    Clock::time_point tried;   // 上次写副本是什么时候，没写成也算
    std::string copy_problem;  // 那一次没有写成的原因
    bool changed = false;      // 在副本之后变过
    bool lost = false;         // 副本被别的程序删掉了，以后写出全部的代码页

    fs::path folder;  // 用到时才创建
    Hold folder_hold;
    std::map<std::uint64_t, Saved> pages;
    std::vector<std::pair<std::string, std::string>> beyond;  // 代码文件里没有的改动和时间，按先后
    export_files::Names names;
    std::string guide;      // 已经写好的说明
    std::string text_time;  // 到什么时候为止的改动都在
    std::string problem;    // 最近一次没能全部记下的原因
    bool crashed = false;   // 正在记的时候出了严重错误
};

std::mutex g_mutex;
State g_state;
std::string g_crash;  // 已经定下来的说明

bool Frozen() {
    return !g_crash.empty() || project::CrashedIn();
}

std::string HashOf(const std::string& text) {
    Sha256Hash hash;
    hash.Add(text);
    return hash.Finish();
}

// 这一次的改动记成什么时间。以后只按时间分清哪些在存盘以前，所以存过盘以后的一定要晚于 saved_after：同一秒里接着改，
// 或者系统时间被调回去，也不能分错。文件上的时间不能用，网络盘的时钟可能和本机不同。
std::string ItemTime() {
    std::string now = std::max(TimeNow(), g_state.latest);
    if (g_state.source != Source::kSame && now <= g_state.saved_after) {
        now = NextSecond(g_state.saved_after);
    }
    return g_state.latest = now;
}

// 工程自己的文件，没存过盘时为空。
fs::path SourceFile() {
    return FromUtf8(GbkToUtf8(g_state.copy->saving.path));
}

// 见 CheckSaved。出错以后定下说明时也用它。
void CheckSource(const project::SaveMark& now) {
    project::SaveMark& seen = g_state.copy->saving;
    const bool moved = !now.path.empty() && now.path != seen.path;
    const bool saved = moved || now.position != seen.position || (seen.forced && !now.forced);
    seen = {moved ? now.path : seen.path, now.position, now.forced};
    const FileMark file = MarkOf(SourceFile());
    bool touched = moved;
    if (file != FileMark{}) {  // 网络盘可能暂时断开
        touched = touched || file != g_state.source_mark;
        g_state.source_mark = file;
    }
    if (touched || (saved && g_state.source == Source::kSame)) {
        g_state.saved_after = g_state.latest;
    }
    if (saved) {
        g_state.source = Source::kSaved;
        g_state.problem.clear();  // 没记下来的也在文件里了
        g_state.copy_problem.clear();
    } else if (touched) {
        g_state.source = Source::kUnknown;
    }
}

// 有没有代码文件里没有、也没存盘的改动。
bool HasUnsavedBeyond() {
    return std::ranges::any_of(g_state.beyond, [](const auto& each) {
        return g_state.source != Source::kSaved || each.second > g_state.saved_after;
    });
}

std::string WindowName(const std::string& name) {
    return "窗口“" + name + "”";
}

// 窗口改名或删掉以后，还没留下的改动里也跟着改。names 是旧名和新名，新名为空表示删掉了。可能是互相交换，所以要一起换。
void RenameWindows(const std::vector<std::pair<std::string, std::string>>& names) {
    std::erase_if(g_state.beyond, [&](auto& each) {
        for (const auto& [old_name, new_name] : names) {
            const std::string old_part = WindowName(old_name);
            if (const std::size_t at = each.first.find(old_part); at != std::string::npos) {
                each.first.replace(at, old_part.size(), WindowName(new_name));
                return new_name.empty();
            }
        }
        return false;
    });
}

// 同一件事只留最后一次。
void AddBeyond(const std::string& what) {
    std::erase_if(g_state.beyond, [&](const auto& each) { return each.first == what; });
    g_state.beyond.emplace_back(what, ItemTime());
}

fs::path PageFile(const std::string& name) {
    // 名称后面还可能加上区分重名的几个字、.txt 和 .tmp。
    constexpr std::size_t kExtra = 24;
    std::wstring wide = FromUtf8(name);
    const std::size_t used = g_state.folder.native().size() + kExtra;
    wide.resize(std::min<std::size_t>(wide.size(), used + 10 < MAX_PATH ? MAX_PATH - used : 10));
    return g_state.folder / FromUtf8(g_state.names.Add({}, ToUtf8(wide), ".txt"));
}

DWORD CreateFolder() {
    if (!Exists(g_state.folder) && !CreateDirectoryW(g_state.folder.c_str(), nullptr)) {
        return GetLastError();
    }
    if (!g_state.folder_hold) {
        g_state.folder_hold = Hold(g_state.folder);
    }
    return 0;
}

bool HasFolder() {
    return Exists(g_state.folder);
}

std::string FileName(const fs::path& path) {
    return ToUtf8(path.filename().wstring());
}

// 工程自己的文件变过没有。它不在了就不能再让用户用它。
Source SourceNow() {
    return Exists(SourceFile()) ? g_state.source : Source::kSame;
}

// ---------------------------------------------------------------- 说明.txt

// 改名的步骤，从上到下能一个一个做成：新名称还有别的页在用时，先改那一页；互相交换的，先把一个改成临时的名称。
std::string RenameSteps() {
    struct Step {
        bool window;
        std::string from, to, time;
    };
    std::vector<Step> left;
    std::set<std::string> used;
    const auto same = [](const std::string& a, const std::string& b) { return code_text::AsciiLower(a) == code_text::AsciiLower(b); };
    for (const auto& [key, page] : g_state.pages) {
        used.insert({page.copied_name, page.name});
        if (!page.gone && !page.copied_name.empty() && page.copied_name != page.name) {
            left.push_back({!page.has_text, page.copied_name, page.name, page.moved});
        }
    }
    std::string text;
    const auto add = [&](const Step& step, const std::string& to) {
        text += "- " + (step.window ? WindowName(step.from) : step.from) + " → " + (step.window ? WindowName(to) : to) + "　" + step.time + "\n";
    };
    const auto blocks = [&](const Step& step, const Step& other) { return &step != &other && same(step.from, other.to); };
    int number = 0;
    while (!left.empty()) {
        const auto ready = std::ranges::find_if(left, [&](const Step& step) {
            return std::ranges::none_of(left, [&](const Step& other) { return blocks(other, step); });
        });
        if (ready != left.end()) {
            add(*ready, ready->to);
            left.erase(ready);
            continue;
        }
        Step& step = *std::ranges::find_if(left, [&](const Step& each) {
            return std::ranges::any_of(left, [&](const Step& other) { return blocks(each, other); });
        });
        std::string temporary;
        do {
            temporary = "临时名" + std::to_string(++number);
        } while (used.contains(temporary));
        add(step, temporary);
        step.from = temporary;
    }
    return text;
}

bool HasCopy() {
    return Exists(g_state.copy->file.path) || Exists(g_state.first.path);
}

// 不用原来的工程文件时，从哪一份开始补。
std::string OpenCopy() {
    if (!HasCopy()) {
        return "打开原来的工程文件";
    }
    return "把" + (Exists(g_state.copy->file.path) ? "工程副本“" + FileName(g_state.copy->file.path) + "”"
                            : "“" + FileName(g_state.first.path) + "”（AI 第一次修改之前的完整工程）") +
           "复制到原来工程所在的文件夹，打开复制出来的那一份";
}

// 说明的开头：用哪一份工程，补哪些。last 是最后一项改动的时间。
std::string WhichProject(const std::string& last, bool final) {
    const std::string after = "只补时间晚于 " + g_state.saved_after + " 的改动。\n";
    constexpr char kNames[] =
        "它里面的页名可能和这里写的不一样（存盘以前改过名、新建或删除过）：先用 list_pages 列出它现在有哪些页，对上号再动手。\n";
    const std::string source = "“" + FileName(SourceFile()) + "”";
    std::string text;
    switch (SourceNow()) {
        case Source::kSame:
            text = "先" + OpenCopy() + "，再按顺序全部补上。\n";
            break;
        case Source::kSaved:
            text = "工程在 " + g_state.saved_after + " 以后存过盘，先打开原来的工程文件" + source + "，";
            text += last > g_state.saved_after ? after + kNames : "这里的改动应该都在里面了。\n";
            text += HasCopy() ? "如果它打不开或者内容不对，就" + OpenCopy() + "，再按顺序全部补上。\n" : std::string();
            break;
        case Source::kUnknown:
            text = "原来的工程文件" + source + "在 " + g_state.saved_after + " 以后变过，看不出是谁改的。先问用户：是不是在出错的这个易语言里存过盘？\n";
            text += "是：打开原来的工程文件，";
            text += last > g_state.saved_after ? after + kNames : "这里的改动应该都在里面了。\n";
            text += "不是，或者说不准：" + OpenCopy() + "，再按顺序全部补上。\n";
            break;
    }
    if (!final) {
        text += "如果 " + last + " 以后又在同一个易语言里存过盘，这些改动就都在原来的工程文件里了，直接打开它，不用补。\n";
    }
    return text;
}

// final 表示已经出错，不会再有改动，也不会再存盘。
std::string Guide(bool final) {
    std::string gone_windows, gone, added, texts, beyond, last;
    for (const auto& [key, page] : g_state.pages) {
        const std::string name = page.has_text ? page.name : WindowName(page.name);
        const std::string note = page.note.empty() ? std::string() : "（" + page.note + "）";
        last = std::max({last, page.changed, page.moved});
        if (page.gone) {
            (page.has_text ? gone : gone_windows) += "- " + name + "　" + page.moved + "\n";
            continue;
        }
        if (page.copied_name.empty() && page.has_text && !g_state.lost) {
            added += "- " + name + note + "　" + page.moved + "\n";
        }
        if (!page.on_disk.empty()) {
            texts += "- " + name + (g_state.lost ? note : std::string()) + "：" + FileName(page.file) + "　" + page.changed + "\n";
        }
    }
    for (const auto& [what, time] : g_state.beyond) {
        beyond += "- " + what + "　" + time + "\n";
        last = std::max(last, time);
    }
    const std::string renamed = g_state.lost ? std::string() : RenameSteps();
    if (gone_windows.empty() && gone.empty() && renamed.empty() && beyond.empty() && added.empty() && texts.empty()) {
        return {};
    }
    auto section = [number = 0](const char* title, const std::string& lines) mutable {
        return lines.empty() ? std::string() : "\n" + std::to_string(++number) + ". " + title + "\n" + lines;
    };
    std::string text = "这里是 " + g_state.copy->time + " 以后的改动，用来在易语言出严重错误以后找回没存盘的内容。\n\n";
    if (g_state.lost) {
        text += "和它配套的工程副本不见了，可能被杀毒软件或清理工具删掉了，所以这里放的是全部代码页。"
                "工程里多出来的代码页是后来改了名或删掉的，没有的要先新建。\n";
    }
    text += WhichProject(last, final);
    text += "每一项后面是它最后变化的时间。已经是这样的跳过。\n";
    // 先删掉、再改名，后面同名的新页才不会被拒绝，也不会被当成旧的删掉。窗口还在时，它的程序集删不掉。
    text += section("删除（窗口用 delete_form，别的用 delete_page）", gone_windows + gone);
    text += section("改名（rename_item，窗口用 edit_form），用到它的地方会一起改。要照这个先后一个一个改", renamed);
    text += section("这些改动没有内容可以照抄，要重新做。用户可能撤销过其中一些，动手以前先问一下", beyond);
    text += section("新建代码页（add_page，text 只给对应文件的第一行，全部内容在下一步写入）\n"
                    "   第一行里写了基类的建不了：先不带 text 新建，再请用户在易语言里填上基类", added);
    text += section("用文件里的内容换掉整页（write_page）。先补数据类型、全局变量、DLL命令和常量，再补别的\n"
                    "   常量要用 write_constants 逐个补：文件里是全部常量，长文本也是全文，工程里多出来的是后来删掉的", texts);
    text += "\n用户自己在易语言里改的窗口、图片、声音、易模块和支持库，这里没有列出来。\n";
    return text;
}

// 说明跟着改动一起更新。返回错误码。
DWORD WriteGuide(bool final = false) {
    if (g_state.copy->encrypted) {
        return 0;
    }
    std::string text = Guide(final);
    if (text.empty() && g_state.guide.empty()) {
        return 0;
    }
    if (text.empty()) {
        text = "这个文件夹里没有要补的改动。\n";
    }
    const fs::path file = g_state.folder / kGuide;
    if (text == g_state.guide && Exists(file)) {
        return 0;
    }
    DWORD error = CreateFolder();
    if (error == 0) {
        error = Replace(file, WithReturns(text));
    }
    if (error == 0) {
        g_state.guide = std::move(text);
    }
    return error;
}

// ---------------------------------------------------------------- 给用户的话

constexpr char kNoText[] = "工程有密码，没加密的内容不能写到磁盘上";

// 自动留下的这一份在哪里、怎么用，给出每一样的完整路径。
std::string CopyAdvice() {
    const Copy& copy = *g_state.copy;
    const std::string folder = "（到 " + g_state.text_time + " 为止）：" + ToUtf8(g_state.folder.wstring()) + "\n";
    if (!Exists(copy.file.path)) {
        std::string text;
        if (HasFolder()) {
            text = (g_state.lost ? "   全部代码" : "   改过的代码") + folder +
                   "   用法：让 AI 先看这个文件夹里的“说明.txt”，照它补到工程里。窗口、图片、声音和易模块的改动不在里面。\n";
        }
        if (Exists(g_state.first.path)) {
            text += "   AI 第一次修改之前的完整工程（" + g_state.first_time + " 的样子）：" + ToUtf8(g_state.first.path.wstring()) + "\n";
        }
        return text;
    }
    std::string text = "   工程副本（" + copy.time + " 的样子" + (copy.encrypted ? "，打开时要输入同样的密码" : "") + "）：" +
                       ToUtf8(copy.file.path.wstring()) + "\n";
    if (HasFolder()) {
        text += "   在它之后的改动" + folder;
    }
    text += "   用法：把工程副本复制到原来工程所在的文件夹，用易语言打开复制出来的那一份，不要直接打开备份文件夹里的。";
    if (HasFolder()) {
        text += "再让 AI 先看“在它之后的改动”里的“说明.txt”，照它把后来的改动补上。\n"
                "   找不回来的：在那以后改过的窗口、图片、声音和易模块，要照“说明.txt”里列的重新做；用户自己在界面上改的可能没有列全。\n";
    } else {
        text += "这个时间以后的改动不在里面";
        text += copy.encrypted ? std::string("：") + kNoText + "。\n" : "。\n";
    }
    return text;
}

// 用原来的工程文件时，存盘以后的改动怎么办。
std::string AfterSaving() {
    const auto later = [](const std::string& time) { return time > g_state.saved_after; };
    if (HasFolder() && (std::ranges::any_of(g_state.pages, [&](const auto& each) { return later(each.second.changed) || later(each.second.moved); }) ||
                        std::ranges::any_of(g_state.beyond, [&](const auto& each) { return later(each.second); }))) {
        return "   打开以后，让 AI 先看“在它之后的改动”里的“说明.txt”（路径在下面），只补时间晚于 " + g_state.saved_after + " 的。\n";
    }
    return g_state.copy->encrypted ? "   存盘以后如果又改过，没有留下：" + std::string(kNoText) + "。\n"
                                   : "   存盘以前的改动应该都在里面。用户存盘以后自己又改过的，可能没有留下。\n";
}

std::string FilesAdvice() {
    const std::string source = ToUtf8(SourceFile().wstring()) + "\n";
    const std::string copy = CopyAdvice();
    std::string text;
    switch (SourceNow()) {
        case Source::kSame:
            text = Exists(g_state.copy->file.path)
                       ? "2. 没存盘的改动，出错之前已经自动留了一份：\n"
                       : "2. 自动留的工程副本不见了，可能被杀毒软件或清理工具删掉了。" +
                             std::string(copy.empty() ? "没存盘的改动只能试试第 3 条。\n" : "还剩下这些：\n");
            text += copy;
            break;
        case Source::kSaved:
            text = "2. 工程在 " + g_state.saved_after + " 以后存过盘，先用原来的工程文件：" + source + AfterSaving();
            text += copy.empty() ? std::string() : "   如果它打不开或者内容不对，再用自动留的这一份：\n" + copy;
            break;
        case Source::kUnknown:
            text = "2. 原来的工程文件在 " + g_state.saved_after + " 以后变过（文件上的时间是 " +
                   Format(ToLocal(MarkOf(SourceFile()).written)) +
                   "），看不出是谁改的：可能是用户在这个易语言里存过盘，也可能是别的程序，例如另一个易语言、Git 或网盘同步。"
                   "请先问用户，再选一份来用，另一份先留着：\n"
                   "   （一）是用户在这个易语言里存的盘，用原来的工程文件：" + source + AfterSaving() +
                   "   （二）不是，或者说不准，用自动留的这一份：\n" + copy;
            break;
    }
    if (!g_state.problem.empty()) {
        text += "   最后的改动没有全部留下：" + g_state.problem + "。\n";
    }
    if (g_state.crashed) {
        text += "   出错以前的最后一次修改可能没有留下，恢复以后先检查它在不在。\n";
    }
    return text;
}

std::string AdviceLocked(std::uint32_t project) {
    const bool ours = g_state.copy && g_state.copy->project == project;
    if (ours) {
        CheckSource(project::SaveMarkAtCrash().value_or(g_state.copy->saving));  // 上次写入以后，用户可能又存过盘
    }
    return "易语言内存里的工程可能已经损坏，ELinker 也不再读取它。请把下面几条转告用户：\n"
           "1. 不要按“保存”。退出易语言时如果问“是否保存”，请选“否”。直接保存会用可能已经损坏的内容盖掉原来的工程文件。\n" +
           (ours ? FilesAdvice()
                 : "2. 这次打开工程以后，ELinker 没有改过它，也没有留下副本。没存盘的改动只能试试第 3 条。\n") +
           "3. 现在易语言里的内容也可以留一份，可能不完整：点菜单“程序”里的“另存为”，换一个新的文件名，不要选原来的文件；"
           "问要不要复制支持库和易模块时选“否”。\n"
           "4. 然后退出易语言，再重新打开。";
}

}  // namespace

// ---------------------------------------------------------------- 备份文件夹

Hold::Hold(const fs::path& path) {
    // 不允许别人删除和改名，读取和复制可以。直接打开它的易语言也存不了盘，所以要先复制出来再打开。
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                                    FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    handle_ = file == INVALID_HANDLE_VALUE ? nullptr : file;
}

Hold::~Hold() {
    if (handle_) {
        CloseHandle(handle_);
    }
}

Draft::Draft(const fs::path& folder)
    : folder_(folder), path_(folder / (Stamp() + L"-" + std::to_wstring(GetCurrentProcessId()) + L".tmp")) {
    std::error_code ignored;
    fs::create_directories(folder, ignored);  // 失败时后面写文件也会失败，在那里一起报告
}

Draft::~Draft() {
    DeleteFileW(path_.c_str());
}

bool Draft::Write(std::string_view first, std::string_view second) {
    const DWORD error = WriteWhole(path_, CREATE_NEW, first, second);
    if (error != 0) {
        problem_ = Why(error, path_);
    }
    return error == 0;
}

Backup Draft::Commit(Kind kind, const std::wstring& project) {
    const std::wstring name = L" " + PlainName(project);
    const wchar_t* const ending = kind == Kind::kFirst ? L"" : kind == Kind::kRecovery ? kCopyEnding : kSaveEnding;
    const Naming naming;
    for (int attempt = 0;; ++attempt) {
        // 这个时间已经有人用了，就等到下一个。
        const fs::path base = folder_ / (Stamp() + name);
        DWORD error = ERROR_ALREADY_EXISTS;
        const auto taken = [&](const wchar_t* tail) { return Exists(base.wstring() + tail); };
        if (!taken(L".e") && !taken(L"（恢复用）.e") && !taken(L"（保存前）.e") && !taken(kFolderEnding)) {
            Backup backup{base.wstring() + ending + L".e", {}};
            error = Move(path_, backup.path, 0);
            if (error == 0) {
                backup.hold = Hold(backup.path);
                if (backup.hold) {
                    Prune(folder_);
                    return backup;
                }
                error = GetLastError();
            }
        }
        if (attempt == 20 || (error != ERROR_ALREADY_EXISTS && error != ERROR_FILE_EXISTS)) {
            problem_ = Why(error, base);
            return {};
        }
        Sleep(5);
    }
}

std::wstring PlainName(std::wstring project) {
    for (std::size_t before = 0; before != project.size();) {
        before = project.size();
        if (HasStamp(project)) {
            project.erase(0, kStamp.size());
        }
        for (const std::wstring_view ending : {kCopyEnding, kSaveEnding, kFolderEnding, kNoteEnding}) {
            if (project.ends_with(ending)) {
                project.resize(project.size() - ending.size());
            }
        }
    }
    if (project.size() > kLongestName) {
        project.resize(kLongestName);
        if (IS_HIGH_SURROGATE(project.back())) {
            project.pop_back();
        }
    }
    return project.empty() ? L"工程" : project;
}

void Prune(const fs::path& folder) {
    std::map<std::wstring, Group> groups;  // 键以时间开头，所以旧的在前
    std::error_code ignored;
    for (const auto& entry : fs::directory_iterator(folder, ignored)) {
        std::wstring name = entry.path().filename().wstring();
        if (name.ends_with(L".tmp")) {
            // 易语言中途崩溃时留下的。太新的可能是别的易语言正在写。
            name.resize(kStamp.size() - 1);
            if (HasStamp(name + L" .") && fs::file_time_type::clock::now() - entry.last_write_time(ignored) > std::chrono::minutes(1)) {
                fs::remove(entry.path(), ignored);
            }
            continue;
        }
        if (!HasStamp(name)) {
            continue;  // 不是我们写的
        }
        const auto cut = [&](const std::wstring& ending) {
            const bool found = name.ends_with(ending);
            name.resize(name.size() - (found ? ending.size() : 0));
            return found;
        };
        int kind = kKinds;
        if (cut(std::wstring(kNoteEnding) + L".txt")) {
            kind = kTold;
        } else if (cut(kFolderEnding)) {
            kind = kRecoveries;
        } else if (name.ends_with(std::wstring(kSaveEnding) + L".e")) {
            kind = kSaves;  // 自己一组
        } else if (cut(std::wstring(kCopyEnding) + L".e")) {
            kind = kRecoveries;
        } else if (cut(L".e")) {
            kind = kFirsts;
        } else {
            continue;
        }
        Group& group = groups[name];
        const bool project = entry.path().extension() == L".e";
        group.paths.insert(project ? group.paths.begin() : group.paths.end(), entry.path());
        if (kind == kTold || (kind != kRecoveries && group.kind != kTold)) {
            group.kind = kind;
        }
    }
    std::size_t total[kKinds]{};
    for (const auto& [name, group] : groups) {
        ++total[group.kind];
    }
    std::size_t kept[kKinds]{};
    for (auto& [name, group] : std::views::reverse(groups)) {
        if (total[group.kind] <= kKept[group.kind] ||
            std::ranges::any_of(group.paths, [](const fs::path& path) { return EditedByUser(path) || InUse(path); }) ||
            ++kept[group.kind] <= kKept[group.kind]) {
            continue;
        }
        for (const fs::path& path : group.paths) {
            fs::remove_all(path, ignored);
        }
    }
}

bool EditedByUser(const fs::path& file) {
    // 我们自己是一口气写完的，修改时间和文件名开头的时间只差几秒。
    SYSTEMTIME stamp{};
    FILETIME begun{};
    FILETIME written{};
    if (file.extension() != L".e" ||
        swscanf_s(file.filename().c_str(), L"%4hu%2hu%2hu-%2hu%2hu%2hu-", &stamp.wYear, &stamp.wMonth, &stamp.wDay,
                  &stamp.wHour, &stamp.wMinute, &stamp.wSecond) != 6 ||
        !SystemTimeToFileTime(&stamp, &begun)) {
        return false;
    }
    const std::uint64_t time = MarkOf(file).written;
    const SYSTEMTIME local = ToLocal(time);
    if (time == 0 || !SystemTimeToFileTime(&local, &written)) {
        return false;
    }
    const auto ticks = [](const FILETIME& each) {
        return static_cast<long long>(static_cast<unsigned long long>(each.dwHighDateTime) << 32 | each.dwLowDateTime);
    };
    constexpr long long kMinute = 600'000'000;
    return ticks(written) - ticks(begun) > kMinute;
}

// ---------------------------------------------------------------- 恢复文件

std::string TimeNow() {
    SYSTEMTIME now;
    GetLocalTime(&now);
    return Format(now);
}

void Start(Copy copy, const std::vector<Page>& pages) {
    const std::lock_guard lock(g_mutex);
    if (Frozen()) {
        return;
    }
    State old = std::exchange(g_state, {});
    g_state.tried = Clock::now();
    g_state.text_time = g_state.latest = copy.time;
    std::wstring name = copy.file.path.stem().wstring();
    if (copy.kind == Kind::kRecovery) {
        name.resize(name.size() - std::size(kCopyEnding) + 1);
    }
    g_state.folder = copy.file.path.parent_path() / (name + kFolderEnding);
    g_state.names.Add({}, "说明", ".txt");  // 占住这个名字
    for (const Page& page : pages) {
        Saved& saved = g_state.pages[page.key];
        saved.copied_name = saved.name = page.name;
        saved.note = page.note;
        saved.has_text = page.has_text;
    }
    // 新的已经写好了，才删旧的。打开工程后的第一份备份不删，它按份数清理。
    if (old.copy && old.copy->project == copy.project) {
        g_state.first = std::move(old.first);
        g_state.first_time = std::move(old.first_time);
        std::error_code ignored;
        old.folder_hold = {};
        fs::remove_all(old.folder, ignored);
        if (old.copy->kind == Kind::kFirst) {
            g_state.first = std::move(old.copy->file);
            g_state.first_time = std::move(old.copy->time);
        } else {
            old.copy->file.hold = {};
            if (!EditedByUser(old.copy->file.path)) {
                fs::remove(old.copy->file.path, ignored);
            }
        }
    }
    g_state.copy = std::move(copy);
    g_state.source_mark = MarkOf(SourceFile());
}

void SetCopied(const std::vector<Page>& pages) {
    const std::lock_guard lock(g_mutex);
    for (const Page& page : pages) {
        if (page.has_text) {
            g_state.pages[page.key].copied = HashOf(page.text);
        }
    }
}

bool Due(std::uint32_t project, bool encrypted, bool changed, When when) {
    const std::lock_guard lock(g_mutex);
    if (!g_state.copy || g_state.copy->project != project) {
        return true;
    }
    const Copy& copy = *g_state.copy;
    const bool other = encrypted != copy.encrypted;  // 刚设了或者去掉了密码
    if (other && g_state.copy_problem.empty()) {
        return true;
    }
    if (!other && !changed && !g_state.changed && Exists(copy.file.path)) {
        return false;
    }
    const int intervals = encrypted || !g_state.beyond.empty() ? kShortIntervals : kIntervals;
    if (when == When::kWriting && Clock::now() - g_state.tried < copy.cost * intervals) {
        return false;
    }
    std::error_code error;
    const std::uintmax_t size = fs::file_size(copy.file.path, error);
    ULARGE_INTEGER available{};
    if (!error && GetDiskFreeSpaceExW(copy.file.path.parent_path().c_str(), &available, nullptr, nullptr) &&
        available.QuadPart / 10 < size) {
        g_state.copy_problem = "磁盘快满了";  // 留给用户存盘
        return false;
    }
    return true;
}

void Postpone(const std::string& reason) {
    const std::lock_guard lock(g_mutex);
    g_state.tried = Clock::now();
    g_state.copy_problem = reason;
}

void Changed(const std::string& beyond_text) {
    const std::lock_guard lock(g_mutex);
    if (Frozen() || !g_state.copy) {
        return;
    }
    g_state.changed = true;
    if (!beyond_text.empty()) {
        AddBeyond(beyond_text);
    }
}

void CheckSaved(std::uint32_t project, const project::SaveMark& now) {
    const std::lock_guard lock(g_mutex);
    if (Frozen() || !g_state.copy) {
        return;
    }
    if (g_state.copy->project == project) {
        CheckSource(now);
        return;
    }
    // 换了工程，上一个有没有留好就不用再提了。
    g_state.problem.clear();
    g_state.copy_problem.clear();
    g_state.lost = false;
}

bool Keep(const std::vector<Page>& pages, bool all) {
    const std::lock_guard lock(g_mutex);
    if (Frozen() || !g_state.copy) {
        return false;
    }
    g_state.changed = true;
    if (g_state.copy->encrypted) {
        return true;
    }
    if (!g_state.lost && !Exists(g_state.copy->file.path)) {
        if (!all) {
            return false;
        }
        g_state.lost = true;
    }
    const std::string now = ItemTime();
    std::vector<fs::path> old_files;  // 新的说明写好以后才删
    std::set<std::uint64_t> seen;
    std::vector<std::pair<std::string, std::string>> windows;  // 改了名的和删掉的，见 RenameWindows
    for (const Page& page : pages) {
        seen.insert(page.key);
        if (const auto found = g_state.pages.find(page.key);
            !page.has_text && found != g_state.pages.end() && !found->second.gone && found->second.name != page.name) {
            windows.emplace_back(found->second.name, page.name);
        }
    }
    // 先看少了哪些：删掉以后可能又有同名的。
    for (auto each = g_state.pages.begin(); all && each != g_state.pages.end();) {
        Saved& saved = each->second;
        if (seen.contains(each->first) || saved.gone) {
            ++each;
            continue;
        }
        if (!saved.has_text) {
            windows.emplace_back(saved.name, std::string());
        }
        old_files.push_back(std::exchange(saved.file, {}));
        if (saved.copied_name.empty()) {
            each = g_state.pages.erase(each);
            continue;
        }
        saved.on_disk.clear();
        saved.gone = true;
        saved.name = saved.copied_name;
        saved.moved = now;
        ++each;
    }
    RenameWindows(windows);

    DWORD error = 0;
    for (const Page& page : pages) {
        const auto [found, added] = g_state.pages.try_emplace(page.key);
        Saved& saved = found->second;
        if (added || saved.gone) {
            saved.gone = false;
            saved.moved = now;
            const std::string created = "新建" + WindowName(page.name);
            if (added && !page.has_text &&
                std::ranges::none_of(g_state.beyond, [&](const auto& each) { return each.first == created; })) {
                AddBeyond(created);  // 用户自己建的
            }
        }
        const bool renamed = saved.name != page.name;
        if (renamed) {
            saved.name = page.name;
            saved.moved = now;
        }
        saved.note = all || added ? page.note : saved.note;  // 只给一页的，没有查过这个
        saved.has_text = page.has_text;
        if (!page.has_text) {
            continue;
        }
        // 写成过文件的就一直留着，变回去了也照样写：用户中间可能存过盘。
        const std::string hash = HashOf(page.text);
        if (!hash.empty() && (saved.file.empty() && !g_state.lost ? hash == saved.copied
                                                                  : !renamed && hash == saved.on_disk && Exists(saved.file))) {
            continue;
        }
        const fs::path file = renamed || saved.file.empty() ? PageFile(page.name) : saved.file;
        DWORD failed = CreateFolder();
        if (failed == 0) {
            failed = Replace(file, page.text);
        }
        if (failed == 0) {
            if (saved.file != file) {
                old_files.push_back(std::exchange(saved.file, file));
            }
            saved.on_disk = hash;
            saved.changed = now;
            continue;
        }
        error = failed;
        g_state.problem = Why(failed, file);
        if (saved.on_disk.empty()) {
            saved.file = file;  // 下次还写到这里。有旧文件时留着旧的
        }
    }
    if (const DWORD failed = WriteGuide(); failed != 0) {
        error = failed;
        g_state.problem = Why(failed, g_state.folder / kGuide);
    } else {
        for (const fs::path& file : old_files) {
            DeleteFileW(file.c_str());
        }
    }
    if (error != 0) {
        return false;
    }
    g_state.problem.clear();
    g_state.text_time = now;
    return true;
}

void Missed(const std::string& reason) {
    const std::lock_guard lock(g_mutex);
    if (project::CrashedIn()) {
        g_state.crashed = true;
    } else if (!Frozen()) {
        g_state.problem = reason;
    }
}

void ProjectSaved() {
    const std::lock_guard lock(g_mutex);
    if (Frozen() || !g_state.copy) {
        return;
    }
    g_state.source = Source::kSaved;
    g_state.source_mark = MarkOf(SourceFile());
    g_state.saved_after = g_state.latest;
    g_state.problem.clear();
    g_state.copy_problem.clear();
}

std::string Warning() {
    if (project::CrashedIn()) {
        return "发生了严重错误，修改、编译和保存都已停用。" + CrashAdvice();
    }
    const std::lock_guard lock(g_mutex);
    if (!g_state.copy) {
        return {};
    }
    const bool copy_matters = g_state.copy->encrypted || HasUnsavedBeyond();
    const std::string& reason = !g_state.problem.empty() || !copy_matters ? g_state.problem : g_state.copy_problem;
    if (!reason.empty()) {
        return "没存盘的改动没能全部留进恢复文件：" + reason +
               "。万一接着出严重错误，最近的改动找不回来，请提醒用户尽快自己存盘。";
    }
    if (g_state.lost && (g_state.source != Source::kSaved || HasUnsavedBeyond())) {
        return "恢复用的工程副本不见了，可能被杀毒软件或清理工具删掉了。代码另外留着，窗口、图片这些没有。请提醒用户尽快自己存盘。";
    }
    return {};
}

std::string Advice(std::uint32_t project) {
    const std::lock_guard lock(g_mutex);
    return AdviceLocked(project);
}

std::string ReportCrash(std::uint32_t project) {
    const std::lock_guard lock(g_mutex);
    if (g_crash.empty()) {
        std::string text = AdviceLocked(project);
        if (g_state.copy && g_state.copy->project == project) {
            if (HasFolder()) {
                WriteGuide(true);  // 写不成时，原来的那一份照样能用
            }
            // 副本不在时，说的是第一份备份；它也没有就跟着代码文件夹。
            const fs::path& told = !Exists(g_state.copy->file.path) && Exists(g_state.first.path) ? g_state.first.path
                                                                                                 : g_state.copy->file.path;
            std::wstring name = told.stem().wstring();
            if (name.ends_with(kCopyEnding)) {
                name.resize(name.size() - std::size(kCopyEnding) + 1);
            }
            const fs::path note = told.parent_path() / (name + kNoteEnding + L".txt");
            if (Replace(note, WithReturns(TimeNow() + " 发生严重错误。" + text + "\n")) == 0) {
                text += "\n这些话也存在同一个备份文件夹的“" + FileName(note) + "”里，关掉对话以后还能看到。";
            }
        }
        g_crash = std::move(text);
    }
    return g_crash;
}

std::string CrashAdvice() {
    const std::optional<project::Identity> crashed = project::CrashedIn();
    return crashed ? ReportCrash(crashed->number) : std::string();
}

}  // namespace recovery
