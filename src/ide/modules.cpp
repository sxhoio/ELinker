#include "ide/modules.h"

#include <epl_sdk.h>

#include <PublicIDEFunctions.h>
#include <detours.h>

#include <algorithm>
#include <iterator>
#include <string_view>
#include <utility>

#include "function_ref.h"
#include "ide.h"
#include "ide/access.h"
#include "ide/page_writer.h"
#include "ide/project.h"
#include "text.h"

// 工程对象 +0x1B8 是模块记录的指针数组，+0x1BC 是个数，先后和 FN_GET_ECOM_FILE_NAME 的序号一致。
// 依据：程序树构建代码（0x48EF49）逐个读这个数组，撤销模块增删的代码（0x4ABB00）也操作它。
// 一条记录：+4 名称（CString），+8 路径；+0x130 和 +0x144 是两个缓冲区对象（数据指针 +8，字节数 +0x10），
// 分别是一串起始编号和一串个数，合起来是这个模块占用的编号段（和 .e 文件里的记录格式一致）。
namespace modules {
namespace {

using namespace project::access;

const std::size_t kModules = ide_version::ProjectField(0x1B8);
const std::size_t kModuleCount = ide_version::ProjectField(0x1BC);
constexpr std::size_t kProjectLibraryNames = 0x98;  // 工程引用的支持库：文本指针数组，后面是个数
constexpr std::size_t kProjectLibraryInfos = 0xAC;  // 同样的顺序，LIB_INFO* 数组和个数，没加载的是空指针
constexpr std::size_t kStarts = 0x130;
constexpr std::size_t kCounts = 0x144;
constexpr std::size_t kBufferData = 0x08;
constexpr std::size_t kBufferLength = 0x10;
constexpr std::uint32_t kNumberMask = 0x00FFFFFF;  // 编号的高 8 位是类别
constexpr std::uint32_t kMaxModules = 1000;
constexpr std::uint32_t kMaxRanges = 1000;  // 一个模块的编号段

constexpr std::uintptr_t kLoadedLibraries = 0x675B68;  // LIB_INFO* 数组
constexpr std::uintptr_t kLoadedLibrariesBytes = 0x675B88;
constexpr std::uintptr_t kLoadedLibraryFiles = 0x675B54;  // CString 数组，顺序相同
constexpr std::string_view kPlainSubsHolder = "__HIDDEN_TEMP_MOD__";  // 装着一个模块的普通子程序的隐藏程序集

std::uint32_t ModuleCount() {
    const std::uint32_t count = Field<std::uint32_t>(kProject, kModuleCount);
    return count <= kMaxModules ? count : 0;
}

const void* ModuleRecord(std::uint32_t index) {
    return Field<const void* const*>(kProject, kModules)[index];
}

// 把一个模块占用的编号段接到 ranges 后面。
void AddRanges(const void* record, int module, std::vector<Owners::Range>& ranges) {
    const auto array = [record](std::size_t offset) {
        return std::pair(Field<const std::uint32_t*>(record, offset + kBufferData),
                         Field<std::uint32_t>(record, offset + kBufferLength) / 4);
    };
    const auto [starts, start_count] = array(kStarts);
    const auto [counts, count_count] = array(kCounts);
    for (std::uint32_t i = 0; i < std::min({start_count, count_count, kMaxRanges}); ++i) {
        ranges.push_back({starts[i] & kNumberMask, counts[i], module});
    }
}

// 官方功能给出的是完整路径；记录里的可能是相对易语言模块目录的写法。
std::string ModulePath(int index) {
    char buffer[1024] = {};
    ide::RunFunction(FN_GET_ECOM_FILE_NAME, reinterpret_cast<void*>(index), buffer);
    return buffer;
}

// IDE 没有给出时返回 -1。
int OfficialCount() {
    int count = -1;
    return ide::RunFunction(FN_GET_NUM_ECOM, &count, nullptr) ? count : -1;
}

int RequireCount() {
    int count = -1;
    Protect("读取模块列表", [&] { count = OfficialCount(); });
    if (count < 0) {
        throw project::Error(project::Error::Reason::kFailed, "IDE 没有给出模块个数");
    }
    return count;
}

// ---------------------------------------------------------------- 提示框

// 导入和移除期间，IDE 弹的提示框自动回答：只有“确定”的点确定，要做选择的一律选不改动的那个，并记作没做成。
// 用法和编译时的接管相同（compile/ide_run.cpp）。
class Silencer* g_silencer = nullptr;  // 正在进行的接管；为空时钩子什么都不做

class Silencer {
public:
    Silencer();
    ~Silencer();
    Silencer(const Silencer&) = delete;
    Silencer& operator=(const Silencer&) = delete;

    std::vector<std::string> prompts;  // GBK
    bool refused = false;              // 出现过要做选择的提示框或别的对话框

private:
    static int WINAPI OnMessageBoxA(HWND owner, LPCSTR text, LPCSTR caption, UINT type);
    static int WINAPI OnMessageBoxW(HWND owner, LPCWSTR text, LPCWSTR caption, UINT type);
    static BOOL WINAPI OnPostMessageA(HWND window, UINT message, WPARAM wparam, LPARAM lparam);
    static LRESULT CALLBACK OnDialog(int code, WPARAM wparam, LPARAM lparam);
    static Silencer* Current() {
        return g_silencer && GetCurrentThreadId() == g_silencer->thread_ ? g_silencer : nullptr;
    }
    int Reply(std::string_view text, UINT type);
    void Dismiss(HWND dialog);

    const DWORD thread_ = GetCurrentThreadId();
    HHOOK hook_ = nullptr;
    std::vector<HWND> dialogs_;  // 新建、还没处理的对话框
};

auto real_message_box_a = MessageBoxA;
auto real_message_box_w = MessageBoxW;
auto real_post_message_a = PostMessageA;

// 有些失败 IDE 不当场弹框，而是把文字放进这个 CString，再给自己投一条命令，回到主循环才弹（例如“本模块程序
// 未经编译，不能载入”，0x45E448 一带）。不拦下来，框会在我们返回以后弹出，卡住 IDE。
constexpr std::uintptr_t kPendingMessage = 0x676038;
constexpr WPARAM kShowPendingMessage = 0x66;

Silencer::Silencer() {
    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());
    DetourAttach(reinterpret_cast<void**>(&real_message_box_a), reinterpret_cast<void*>(OnMessageBoxA));
    DetourAttach(reinterpret_cast<void**>(&real_message_box_w), reinterpret_cast<void*>(OnMessageBoxW));
    DetourAttach(reinterpret_cast<void**>(&real_post_message_a), reinterpret_cast<void*>(OnPostMessageA));
    if (DetourTransactionCommit() != NO_ERROR) {
        throw project::Error(project::Error::Reason::kFailed, "不能接管 IDE 的提示框，没有修改");
    }
    g_silencer = this;
    hook_ = SetWindowsHookExW(WH_CBT, OnDialog, nullptr, thread_);
}

Silencer::~Silencer() {
    UnhookWindowsHookEx(hook_);
    g_silencer = nullptr;
    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());
    DetourDetach(reinterpret_cast<void**>(&real_message_box_a), reinterpret_cast<void*>(OnMessageBoxA));
    DetourDetach(reinterpret_cast<void**>(&real_message_box_w), reinterpret_cast<void*>(OnMessageBoxW));
    DetourDetach(reinterpret_cast<void**>(&real_post_message_a), reinterpret_cast<void*>(OnPostMessageA));
    DetourTransactionCommit();
}

int Silencer::Reply(std::string_view text, UINT type) {
    int button = IDCANCEL;
    const wchar_t* label = L"取消";
    switch (type & MB_TYPEMASK) {
        case MB_OK: button = IDOK, label = L"确定"; break;
        case MB_YESNO:
        case MB_YESNOCANCEL: button = IDNO, label = L"否"; break;
        case MB_ABORTRETRYIGNORE: button = IDABORT, label = L"中止"; break;
        default: break;
    }
    refused |= button != IDOK;
    prompts.push_back(std::string(text) + ToGbk(std::wstring(L" → ") + label));
    return button;
}

int WINAPI Silencer::OnMessageBoxA(HWND owner, LPCSTR text, LPCSTR caption, UINT type) {
    Silencer* const silencer = Current();
    return silencer ? silencer->Reply(text ? text : "", type) : real_message_box_a(owner, text, caption, type);
}

int WINAPI Silencer::OnMessageBoxW(HWND owner, LPCWSTR text, LPCWSTR caption, UINT type) {
    Silencer* const silencer = Current();
    return silencer ? silencer->Reply(text ? ToGbk(text) : "", type) : real_message_box_w(owner, text, caption, type);
}

BOOL WINAPI Silencer::OnPostMessageA(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    Silencer* const silencer = Current();
    if (silencer && message == WM_COMMAND && wparam == kShowPendingMessage && window == ide::MainWindow()) {
        silencer->refused = true;
        silencer->prompts.push_back(std::string(Text(reinterpret_cast<const void*>(ide_version::Moved(kPendingMessage)), 0)));
        return TRUE;
    }
    return real_post_message_a(window, message, wparam, lparam);
}

LRESULT CALLBACK Silencer::OnDialog(int code, WPARAM wparam, LPARAM lparam) {
    if (Silencer* const silencer = Current()) {
        const HWND window = reinterpret_cast<HWND>(wparam);
        if (code == HCBT_CREATEWND) {
            const CREATESTRUCTW& create = *reinterpret_cast<const CBT_CREATEWNDW*>(lparam)->lpcs;
            if (!(create.style & WS_CHILD) && GetClassLongW(window, GCW_ATOM) == 32770) {
                silencer->dialogs_.push_back(window);
            }
        } else if (code == HCBT_ACTIVATE && std::erase(silencer->dialogs_, window)) {
            silencer->Dismiss(window);  // 此时控件都已建好，窗口还没有显示
        }
    }
    return CallNextHookEx(nullptr, code, wparam, lparam);
}

void Silencer::Dismiss(HWND dialog) {
    std::wstring text;
    const auto append = [&text](HWND window) {
        wchar_t part[500];
        if (GetWindowTextW(window, part, static_cast<int>(std::size(part)))) {
            text += text.empty() ? L"" : L" ";
            text += part;
        }
    };
    append(dialog);
    for (HWND child = GetWindow(dialog, GW_CHILD); child; child = GetWindow(child, GW_HWNDNEXT)) {
        append(child);
    }
    prompts.push_back(ToGbk(L"对话框：" + text + L" → 取消"));
    refused = true;
    PostMessageW(dialog, WM_COMMAND, IDCANCEL, 0);
}

}  // namespace

std::vector<Module> ListModules() {
    CheckAccess();
    std::vector<Module> modules;
    const int official = RequireCount();
    Protect("读取模块列表", [&] {
        const std::uint32_t count = std::min(ModuleCount(), static_cast<std::uint32_t>(official));
        for (std::uint32_t i = 0; i < count; ++i) {
            const void* record = ModuleRecord(i);
            modules.push_back({std::string(Text(record, 4)), ModulePath(static_cast<int>(i))});
        }
    });
    return modules;
}

std::vector<std::string> ModuleSymbols(int index) {
    CheckAccess();
    std::vector<std::string> names;
    Protect("读取模块内容", [&] {
        if (index < 0 || static_cast<std::uint32_t>(index) >= ModuleCount()) {
            return;
        }
        Owners owners;
        AddRanges(ModuleRecord(static_cast<std::uint32_t>(index)), 0, owners.ranges);
        const auto mine = [&owners](std::uint32_t id) { return owners.Find(id) == 0; };
        const auto add = [&names](std::string_view name, const char* prefix = "") {
            if (!name.empty() && !name.starts_with('_') && name != kPlainSubsHolder) {
                names.push_back(prefix + std::string(name));
            }
        };

        // 子程序：只要普通子程序。类方法要通过类的变量调用，查类名就够了。
        const Table assemblies(Part(kAssemblies));
        const Table subs(Part(kSubs));
        for (std::uint32_t i = 0; i < subs.count; ++i) {
            const void* sub = subs.object(i);
            if (mine(subs.ids[i])) {
                const void* owner = assemblies.find(Field<std::uint32_t>(sub, 0x0C));
                if (!owner || Text(owner, 0) == kPlainSubsHolder || Text(owner, 0).empty()) {
                    add(Text(sub, 0));
                }
            }
        }
        for (const std::size_t part : {kAssemblies, kDataTypes, kDllCommands}) {
            const Table table(Part(part));
            for (std::uint32_t i = 0; i < table.count; ++i) {
                if (mine(table.ids[i])) {
                    add(Text(table.object(i), 0));
                }
            }
        }
        // 记录集合：编号和偏移各 count 个，后面每条记录是 4 字节长度加内容。
        for (const std::size_t part : {kGlobalVars, kConstants}) {
            const void* records = Part(part);
            const int count = RecordCount(records);
            const auto* data = count > 0 ? Field<const std::uint32_t*>(records, 0x10) : nullptr;
            for (int i = 0; i < count; ++i) {
                if (!mine(data[i])) {
                    continue;
                }
                const char* content = reinterpret_cast<const char*>(data + 2 * count) + data[count + i] + 4;
                if (part == kConstants) {
                    add(content + 2, "#");  // 标志 2 字节，名称
                } else {
                    // 类型 4 字节，标志 2 字节，数组维数 1 字节和各维大小，名称。
                    add(content + 7 + 4 * static_cast<unsigned char>(content[6]));
                }
            }
        }
    });
    return names;
}

int Owners::Find(std::uint32_t id) const {
    const std::uint32_t number = id & kNumberMask;
    for (const Range& range : ranges) {
        if (number >= range.first && number - range.first < range.count) {
            return range.module;
        }
    }
    return -1;
}

Owners ReadOwners() {
    Owners owners;
    const std::uint32_t count = ModuleCount();
    for (std::uint32_t i = 0; i < count; ++i) {
        owners.names.emplace_back();
        // 一个模块的记录读不出来时只放弃这一个。
        guard::Run([&] {
            const void* record = ModuleRecord(i);
            owners.names.back() = Text(record, 4);
            AddRanges(record, static_cast<int>(i), owners.ranges);
        });
    }
    return owners;
}

std::vector<LibraryRef> ProjectLibraries() {
    CheckAccess();
    std::vector<LibraryRef> libraries;
    Protect("读取支持库", [&] {
        const auto count = std::min(Field<std::uint32_t>(kProject, kProjectLibraryNames + 4), kMaxModules);
        const void* names = Field<const void*>(kProject, kProjectLibraryNames);
        const auto loaded = Field<std::uint32_t>(kProject, kProjectLibraryInfos + 4);
        const void* const* infos = Field<const void* const*>(kProject, kProjectLibraryInfos);
        for (std::uint32_t i = 0; i < count; ++i) {
            // “文件名\r标识\r主版本\r次版本\r名称”
            const std::string_view text = Text(names, i * sizeof(char*));
            LibraryRef library;
            library.file = text.substr(0, text.find('\r'));
            if (const auto last = text.rfind('\r'); last != std::string_view::npos) {
                library.name = text.substr(last + 1);
            }
            library.loaded = i < loaded && infos[i] != nullptr;
            libraries.push_back(std::move(library));
        }
    });
    return libraries;
}

std::vector<LibraryRef> LoadedLibraries() {
    std::vector<LibraryRef> libraries;
    Protect("读取支持库", [&] {
        const std::uint32_t count = std::min(At<std::uint32_t>(kLoadedLibrariesBytes) / 4, kMaxModules);
        const LIB_INFO* const* infos = count ? At<const LIB_INFO* const*>(kLoadedLibraries) : nullptr;
        for (std::uint32_t i = 0; i < count; ++i) {
            // 和工程引用的写法一样，文件名后面可能还跟着标识和版本。
            const std::string_view text = Text(At<const void*>(kLoadedLibraryFiles), i * sizeof(char*));
            libraries.push_back({std::string(text.substr(0, text.find('\r'))),
                                 infos[i]->m_szName ? infos[i]->m_szName : ""});
        }
    });
    return libraries;
}

namespace {

// 接管提示框，执行 work，它返回 IDE 说有没有成功。模块个数要正好变化 delta，中间也没有出现过要做选择的提示，才算做成；
// 否则全部撤掉，工程和原来一样。
Change ChangeModules(const char* action, int delta, FunctionRef<bool()> work) {
    project::CheckWritable();
    Change change;
    const int before = RequireCount();
    project::UndoPoint point;
    Silencer silencer;
    const auto unchanged = [&] { return OfficialCount() == before; };
    if (const DWORD code = guard::Run([&] { change.done = work() && OfficialCount() == before + delta; })) {
        point.Crashed(action, code, unchanged);
    }
    change.done = change.done && !silencer.refused;
    if (!change.done) {
        bool restored = false;
        guard::Run([&] {
            point.Return();
            restored = unchanged();
        });
        if (!restored) {
            throw project::Error(project::Error::Reason::kFailed,
                                 std::string(action) + "没有成功，但模块列表和原来不同了。请让用户检查，或撤销");
        }
    }
    change.prompts = std::move(silencer.prompts);
    return change;
}

}  // namespace

Change AddModule(const std::string& path) {
    return ChangeModules("导入模块", 1, [&] {
        BOOL added = FALSE;
        ide::RunFunction(FN_ADD_NEW_ECOM2, const_cast<char*>(path.c_str()), &added);
        return added != FALSE;
    });
}

Change RemoveModule(int index) {
    return ChangeModules("移除模块", -1, [&] {
        ide::RunFunction(FN_REMOVE_SPEC_ECOM, reinterpret_cast<void*>(index), nullptr);
        return true;
    });
}

}  // namespace modules
