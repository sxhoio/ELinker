#include "ide/project.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <utility>

#include "app_data.h"
#include "ide/access.h"
#include "ide/code_text.h"
#include "ide/entries.h"
#include "ide_info.h"
#include "text.h"

namespace project {

using Reason = Error::Reason;

namespace access {
namespace {

constexpr std::uintptr_t kMainFrame = 0x67602C;  // 主框架对象指针，对象的 +0x1C 是窗口句柄
constexpr std::uintptr_t kPreviewForm = 0x675F84;
constexpr std::uintptr_t kStaticCompiling = 0x676190;
constexpr std::uintptr_t kPackageCompiling = 0x67615C;
constexpr char kCorrupted[] = "之前发生过严重错误，修改、编译和保存都已停用";
constexpr int kIdentityShift = 16;  // 工程标志的高 16 位放我们的编号，见 GetIdentity

std::atomic<bool> g_enabled = false;
std::atomic<bool> g_corrupted = false;
std::atomic<std::uint32_t> g_crashed_in = 0;
SaveMark g_crash_mark;          // g_corrupted 变成真以后不再变
bool g_from_main_loop = false;  // 只在主线程使用

// 直接看内存，不调用 IDE 的函数，所以出错以后也能取。路径读不出来时留空。
SaveMark ReadSaveMark() {
    SaveMark mark;
    guard::Run([&] {
        mark.position = Field<std::uint32_t>(kProject, kSavedUndoPosition);
        mark.forced = Field<int>(kProject, kForceModified) == 1;
        mark.path = Text(kProject, kPath);
    });
    return mark;
}

}  // namespace

void MarkCorrupted() {
    if (!g_corrupted) {
        g_crashed_in = Field<std::uint32_t>(kProject, kFlags) >> kIdentityShift;
        g_crash_mark = ReadSaveMark();
        g_corrupted = true;
    }
}

void Fail(const char* action, DWORD code, bool fatal) {
    ClearBusyFlags();
    char message[200];
    const bool swap_failed = entries::TakeSwapFailure();
    if (code == guard::kCppException && !fatal) {
        std::snprintf(message, sizeof(message), "%s时%s", action, swap_failed ? entries::kSwapFailed : " IDE 报告了错误，可能是内存不足");
        throw Error(Reason::kFailed, message);
    }
    // 内存访问出错，说明数据和预期不同或已经损坏，继续调用只会更糟。
    MarkCorrupted();
    std::snprintf(message, sizeof(message), "%s时发生严重错误（0x%08lX），修改、编译和保存都已停用", action, code);
    throw Error(Reason::kDisabled, message);
}

namespace {

// 用户开着对话框、菜单之类，要等他做完。没有这种情况时返回空。
const char* WaitingForUser() {
    const void* frame = At<const void*>(kMainFrame);
    const HWND window = frame ? Field<HWND>(frame, 0x1C) : nullptr;
    if (!window || GetWindowThreadProcessId(window, nullptr) != GetCurrentThreadId()) {
        return "IDE 主窗口还没有准备好，或者不是在主线程调用";
    }
    if (!IsWindowEnabled(window)) {
        return "IDE 正开着对话框，请关掉后重试";
    }
    GUITHREADINFO gui{.cbSize = sizeof(gui)};
    if (GetGUIThreadInfo(GetCurrentThreadId(), &gui) &&
        gui.flags & (GUI_INMENUMODE | GUI_INMOVESIZE | GUI_POPUPMENUMODE | GUI_SYSTEMMENUMODE)) {
        return "IDE 正打开菜单或拖动窗口，请稍后重试";
    }
    if (At<int>(kPreviewForm) != 0) {
        return "IDE 正在预览窗口，请退出预览后重试";
    }
    return nullptr;
}

bool Working() {
    return At<int>(kUndoTransaction) != -1 || At<int>(kParsing) != 0 || At<int>(kStaticCompiling) != 0 ||
           At<int>(kPackageCompiling) != 0;
}

}  // namespace

void CheckAccess() {
    if (!g_enabled) {
        throw Error(Reason::kDisabled, "没有通过主程序核对，读写功能没有启用");
    }
    if (g_corrupted) {
        throw Error(Reason::kDisabled, kCorrupted);
    }
    if (!g_from_main_loop) {
        throw Error(Reason::kBusy, "IDE 正在打开工程，或者正在执行别的操作，请等几秒再试",
                    !WaitingForUser() && !Working());
    }
    if (const char* const problem = WaitingForUser()) {
        throw Error(Reason::kBusy, problem);
    }
    if (!(Field<std::uint32_t>(kProject, kFlags) & 1)) {
        throw Error(Reason::kNoProject, "IDE 没有打开工程");
    }
    if (Working()) {
        throw Error(Reason::kBusy, "IDE 正在编辑或编译工程，请稍后重试");
    }
}

// 找不到这一页时返回 false。
bool MakeView(PageId id, entries::PageView& view) {
    view.type = static_cast<std::uint32_t>(id.type);
    view.data_types = Part(kDataTypes);
    view.global_vars = Part(kGlobalVars);
    view.dll_commands = Part(kDllCommands);
    view.constants = Part(kConstants);
    view.project = kProject;
    if (id.type == PageType::kCode) {
        view.assembly = Table(Part(kAssemblies)).find(id.object);
        if (!view.assembly) {
            return false;
        }
    }
    return true;
}

bool FormatPage(PageId id, std::string& text) {
    entries::PageView view{};
    if (!MakeView(id, view)) {
        return false;
    }
    entries::Buffer buffer;
    entries::InitBuffer(&buffer);
    // 先取行数：它会清理程序集里已失效的子程序编号，取文本时不再检查这一点。
    const int rows = entries::GetRowCount(&view);
    if (rows > 0) {
        entries::FormatRows(&view, 0, rows - 1, &buffer, 0);
    }
    text.assign(buffer.data, buffer.length);
    entries::FreeBuffer(&buffer);
    // 读、算 hash、写入前核对和恢复都经过这里，所以看到的是同一种写法。
    if (id.type == PageType::kCode) {
        text = code_text::ShowMaskedSwitch(text);
    }
    return true;
}

}  // namespace access

using namespace access;

void NoteCallStack(void* const* frame) {
    // 主循环取到一条消息后的调用关系：
    //   IDE 的 Run → PumpMessage → DispatchMessageA → 系统内部 → MFC 套的窗口过程 → 系统内部 → 我们的窗口过程。
    // 主程序是 MFC 写的，会给主线程上新建的每个顶层窗口套一层自己的窗口过程，用 CallWindowProcA 转给原来的。
    // 这一层只是转发，跳过。它和系统内部的函数都有标准栈帧，沿着 EBP 往外走，
    // 再遇到的第一个主程序里的返回地址就说明是谁派发的。
    static const std::uintptr_t kAfterForward = ide_version::Moved(0x5BE076);   // _AfxActivationWndProc 里 CallWindowProcA 的返回地址
    static const std::uintptr_t kAfterDispatch = ide_version::Moved(0x5C1917);  // PumpMessage 里 DispatchMessageA 的返回地址
    // 增强补丁把那条 6 个字节的 call 换成了 5 个字节的加一个 nop，它的函数最后直接跳进 DispatchMessageA，栈没有变。
    // 原版的这个地址在指令中间，不会是返回地址。
    static const std::uintptr_t kAfterPatchedDispatch = ide_version::Moved(0x5C1916);
    static const std::uintptr_t kAfterPump = ide_version::Moved(0x47DC12);      // Run 里 PumpMessage 的返回地址
    constexpr int kPumpSlots = 4;  // 两个返回地址相隔：消息参数、保存的 edi、保存的 esi
    static const std::uintptr_t kCodeBegin = ide_version::Moved(0x401000);
    static const std::uintptr_t kCodeEnd = ide_version::Moved(0x5F7000);

    access::g_from_main_loop = false;
    void* const* const end = static_cast<void* const*>(reinterpret_cast<const NT_TIB*>(NtCurrentTeb())->StackBase);
    while (frame + 1 + kPumpSlots < end) {
        const auto caller = reinterpret_cast<std::uintptr_t>(frame[1]);
        if (caller >= kCodeBegin && caller < kCodeEnd && caller != kAfterForward) {
            access::g_from_main_loop = (caller == kAfterDispatch || caller == kAfterPatchedDispatch) &&
                                       reinterpret_cast<std::uintptr_t>(frame[1 + kPumpSlots]) == kAfterPump;
            return;
        }
        void* const* const next = static_cast<void* const*>(frame[0]);
        // 没有标准栈帧的函数会把 EBP 挪作他用，这里可能是任意值，例如 0xFFFFFFFF。
        if (next <= frame || next >= end) {
            return;
        }
        frame = next;
    }
}

const char* FixedPageName(PageType type) {
    switch (type) {
        case PageType::kGlobalVar: return "全局变量";
        case PageType::kDataType: return "数据类型";
        case PageType::kDllCommand: return "DLL命令";
        case PageType::kConstant: return "常量";
        case PageType::kPicture: return "图片";
        case PageType::kSound: return "声音";
        default: return "";
    }
}

namespace {

// 隐藏的和没有名称的程序集，程序树里也不显示。
bool IsShown(const void* assembly) {
    constexpr std::uint32_t kHidden = 2;
    return !Text(assembly, 0).empty() && !(Field<std::uint32_t>(assembly, 8) & kHidden);
}

// ---------------------------------------------------------------- 工程文件格式

// 从头走到结束段，返回实际长度；格式不对返回 0。
std::size_t ImageSize(const char* data, std::size_t capacity) {
    constexpr std::size_t kSectionHead = 8 + 0x5C;
    constexpr std::uint32_t kSectionMark = 0x15117319;
    constexpr std::uint32_t kEndSection = 0x07007319;
    if (capacity < 8 || std::memcmp(data, "CNWTEPRG", 8) != 0) {
        return 0;
    }
    std::size_t position = 8;
    while (capacity - position >= kSectionHead) {
        const char* section = data + position;
        if (Field<std::uint32_t>(section, 0) != kSectionMark) {
            return 0;
        }
        const std::uint32_t type = Field<std::uint32_t>(section, 8);
        const std::uint32_t size = Field<std::uint32_t>(section, 8 + 0x30);
        position += kSectionHead;
        if (size > capacity - position) {
            return 0;
        }
        position += size;
        if (type == kEndSection) {
            return size == 0 ? position : 0;  // 它只有段头，见 Image 的构造函数
        }
    }
    return 0;
}

}  // namespace

const std::string& Enable() {
    static const std::string problem = [] {
        const entries::CheckResult check = entries::Check();
        if (check.problem.empty()) {
            g_enabled = true;
            if (!check.hooked.empty()) {
                Log(L"这些内部函数被挂了钩子，不影响使用：" + FromUtf8(check.hooked));
            }
            return std::string();
        }
        std::string hash;
        try {
            hash = IdeSha256();
        } catch (const std::exception&) {
            hash = "读不出来";
        }
        return "读写和编译已停用，以免弄坏工程。" + check.problem + "。e.exe 的 SHA-256：" + hash;
    }();
    return problem;
}

std::vector<Page> ListPages() {
    CheckAccess();
    std::vector<Page> pages;
    Protect("列出页", [&] {
        const Table assemblies(Part(kAssemblies));
        for (std::uint32_t i = 0; i < assemblies.count; ++i) {
            const void* assembly = assemblies.object(i);
            if (!IsShown(assembly)) {
                continue;
            }
            pages.push_back({{PageType::kCode, assemblies.ids[i]}, std::string(Text(assembly, 0)),
                             Field<std::uint32_t>(assembly, 0x44) != 0, Field<std::uint32_t>(assembly, 0x40)});
        }
        const Table forms(Part(kForms));
        for (std::uint32_t i = 0; i < forms.count; ++i) {
            const void* form = forms.object(i);
            pages.push_back({{PageType::kForm, forms.ids[i]}, std::string(Text(form, 0x0C)), false,
                             Field<std::uint32_t>(form, 0x08)});
        }
    });
    for (const PageType type : {PageType::kGlobalVar, PageType::kDataType, PageType::kDllCommand, PageType::kConstant,
                                PageType::kPicture, PageType::kSound}) {
        pages.push_back({{type, 0}, {}, false, 0});
    }
    return pages;
}

std::string ReadPage(PageId id) {
    CheckAccess();
    if (id.type == PageType::kForm) {
        throw Error(Reason::kNoText, "窗口设计页没有代码文本，请改用 read_form");
    }
    std::string text;
    bool found = false;
    Protect("读取页", [&] { found = FormatPage(id, text); });
    if (!found) {
        throw Error(Reason::kNotFound, "找不到这一页，它可能已经被删除，请重新列出页");
    }
    return text;
}

int CountRows(PageId id) {
    CheckAccess();
    if (id.type == PageType::kForm) {
        throw Error(Reason::kNoText, "窗口设计页没有代码文本，请改用 read_form");
    }
    int rows = 0;
    bool found = false;
    Protect("读取页", [&] {
        entries::PageView view{};
        found = MakeView(id, view);
        if (found) {
            rows = entries::GetRowCount(&view);
        }
    });
    if (!found) {
        throw Error(Reason::kNotFound, "找不到这一页，它可能已经被删除，请重新列出页");
    }
    return rows;
}

namespace {

// 窗口设计器没有正常关掉（只销毁了里面的视图窗口）时，IDE 的属性表仍然指着它，已经是失效指针，
// 下次刷新全部页时会用到，运气不好就出错。用户点关闭按钮时 IDE 会自己清空，这里是以防万一。
// 指着的设计器不在打开的页里，就清空属性表。
void DropClosedDesigner() {
    constexpr std::size_t kPropertyPane = 0x594;     // 主框架里的属性表窗口对象
    constexpr std::size_t kCurrentDesigner = 0x8A8;  // 主框架里，属性表正在显示哪个设计器
    char* const frame = At<char*>(kMainFrame);
    void* const shown = Field<void*>(frame, kCurrentDesigner);
    void* const* const editors = At<void* const*>(0x675B34);
    const int count = At<int>(0x675B38);
    if (shown && std::find(editors, editors + count, shown) == editors + count) {
        entries::RefreshPropertyPane(frame + kPropertyPane, nullptr, 0);
    }
}

}  // namespace

void CheckWritable() {
    CheckAccess();
    if (Field<int>(kProject, kDebugState) != 0) {
        throw Error(Reason::kReadOnly, "IDE 正在调试运行，请先结束运行再修改，可以先用 debug 停止");
    }
    if (Field<int>(kProject, kReadOnly) == 1) {
        throw Error(Reason::kReadOnly, "工程处于只读状态，请让用户在 IDE 里取消只读后再修改");
    }
    DropStaleDesigner();
}

void DropStaleDesigner() {
    Protect("清理属性表", DropClosedDesigner);
}

State GetState() {
    CheckAccess();
    State state;
    Protect("读取工程状态", [&] {
        state.path = Text(kProject, kPath);
        state.modified = Field<int>(kProject, kForceModified) == 1 ||
                         Field<int>(kProject, kSavedUndoPosition) != At<int>(kUndoPosition);
        state.debugging = Field<int>(kProject, kDebugState) != 0;
        state.read_only = Field<int>(kProject, kReadOnly) == 1;
    });
    return state;
}

Identity GetIdentity() {
    CheckAccess();
    // IDE 只用标志的最低 3 位，而且只按位读写；它不存进文件。
    static std::uint32_t last = 0;  // 重新加载 ELinker 后从 0 数起，所以先看工程里已有的
    auto& flags = Field<std::uint32_t>(kProject, kFlags);
    if (const std::uint32_t number = flags >> kIdentityShift) {
        last = number;
    } else {
        flags |= ++last << kIdentityShift;
    }
    return {last};
}

std::optional<Identity> CrashedIn() {
    return g_corrupted ? std::optional<Identity>({g_crashed_in}) : std::nullopt;
}

std::optional<SaveMark> SaveMarkAtCrash() {
    return g_corrupted ? std::optional(g_crash_mark) : std::nullopt;
}

SaveMark GetSaveMark() {
    if (g_corrupted) {
        throw Error(Reason::kDisabled, kCorrupted);
    }
    return ReadSaveMark();
}

ChangeMark GetChangeMark() {
    if (g_corrupted) {
        throw Error(Reason::kDisabled, kCorrupted);
    }
    ChangeMark mark{};
    mark.encrypted = true;  // 万一读不出来，宁可当成有密码，不写没加密的内容
    guard::Run([&] {
        constexpr std::size_t kLog = 0x0C;     // 撤销对象里已经提交的记录
        constexpr std::uint32_t kRecent = 512;
        const entries::Buffer& log = Field<entries::Buffer>(entries::kUndo, kLog);
        mark.position = std::min(At<std::uint32_t>(kUndoPosition), log.length);
        mark.recent = 2166136261u;  // FNV-1a
        for (std::uint32_t i = mark.position - std::min(mark.position, kRecent); i < mark.position; ++i) {
            mark.recent = (mark.recent ^ static_cast<unsigned char>(log.data[i])) * 16777619u;
        }
        mark.forced = Field<int>(kProject, kForceModified) == 1;
        mark.encrypted = !Text(kProject, kPassword).empty();
    });
    return mark;
}

std::string OpenPageTail(std::string_view end, std::uint32_t page) {
    if (page == 0) {
        return std::string(end);
    }
    constexpr std::size_t kHead = 8;  // 标记和校验在前面，校验是后面整个段头按 4 字节异或
    constexpr std::size_t kSequence = kHead + 0x24;
    const auto put = [](std::string& text, std::size_t at, std::uint32_t value) { std::memcpy(text.data() + at, &value, 4); };
    const auto fold = [](std::string_view text) {
        std::uint32_t folded = 0;
        for (std::size_t i = 0; i < text.size(); i += 4) {
            std::uint32_t part = 0;
            std::memcpy(&part, text.data() + i, std::min<std::size_t>(4, text.size() - i));
            folded ^= part;
        }
        return folded;
    };
    const auto sign = [&](std::string& section) { put(section, 4, fold(std::string_view(section).substr(kHead, 0x5C))); };

    // 照 IDE 从程序树打开一页以后存出来的样子：哪一页在最前面，然后是每一页的长度、类型、编号和光标位置。
    std::string data("\0\0\0\0\x14\0\0\0\x01\0\0\0\0\xFF\xFF\0\0\0\x80\0\0\0\0\0\0\0\0\0", 28);
    put(data, 9, page);
    std::string open(kHead + 0x5C, '\0');
    std::memcpy(open.data(), end.data(), 4);
    // 段的类型 0x09007319，后面是 IDE 编过码的段名。
    constexpr char kName[] = "\x19\x73\0\x09\xC2\xE0\xB5\xB4\xA3\xC5\xC6\xBB\xC5\xCE\x3B\x19\x73\0\x09\x19\x73\0\x09\x19\x73\0\x09\x19\x73\0\x09\x19\x73";
    std::memcpy(open.data() + kHead, kName, sizeof(kName) - 1);
    const std::uint32_t sequence = Field<std::uint32_t>(end.data(), kSequence);
    put(open, kSequence, sequence);
    put(open, kHead + 0x28, 1);  // 可以没有的段
    put(open, kHead + 0x2C, fold(data));
    put(open, kHead + 0x30, static_cast<std::uint32_t>(data.size()));
    sign(open);
    std::string last(end);
    put(last, kSequence, sequence + 1);
    sign(last);
    return open + data + last;
}

Image::Image(HGLOBAL memory, std::uint32_t page) : memory_(memory) {
    constexpr std::size_t kEnd = 8 + 0x5C;  // 结束段只有段头
    const char* data = static_cast<const char*>(GlobalLock(memory_));
    bytes_ = {data, data ? ImageSize(data, GlobalSize(memory_)) : 0};
    if (!bytes_.empty()) {
        tail_ = OpenPageTail(bytes_.substr(bytes_.size() - kEnd), page);
        bytes_.remove_suffix(kEnd);
    }
    if (bytes_.empty()) {
        GlobalUnlock(memory_);
        GlobalFree(memory_);
        throw Error(Reason::kFailed, "IDE 导出的工程数据不完整");
    }
}

Image::~Image() {
    if (memory_) {
        GlobalUnlock(memory_);
        GlobalFree(memory_);
    }
}

Image::Image(Image&& other) noexcept
    : memory_(std::exchange(other.memory_, nullptr)), bytes_(std::exchange(other.bytes_, {})),
      tail_(std::move(other.tail_)) {}

namespace {

// 检查完再执行 work。protected_project 是调用者以为工程有没有密码，不符就拒绝：没加密的内容不能写到磁盘上。
template <class Work>
void Export(const char* action, bool protected_project, Work work) {
    CheckAccess();
    const char* refused = nullptr;
    Protect(action, [&] {
        if (Field<int>(kProject, kFileType) != 1) {
            // 其他类型在导出时会打开页、弹消息框。
            refused = "当前打开的不是普通源程序，写入前没法备份，所以不能修改";
        } else if (Text(kProject, kPassword).empty() == protected_project) {
            refused = "工程的密码刚刚变了，没有备份，也没有修改。请重试";
        } else {
            // IDE 中途出错时不会恢复这个标志，以后撤销记录里的程序集就会读错。
            guard::Finally(work, [] { At<int>(kExporting) = 0; });
        }
    });
    if (refused) {
        throw Error(Reason::kUnsupported, refused);
    }
}

}  // namespace

bool HasPassword() {
    CheckAccess();
    bool found = false;
    Protect("读取工程状态", [&] { found = !Text(kProject, kPassword).empty(); });
    return found;
}

bool SaveEncrypted(const std::string& path) {
    void* const errors = reinterpret_cast<void*>(ide_version::Moved(0x6761A0));
    constexpr std::size_t kErrorCount = 0x08;
    bool saved = false;
    Export("备份工程", true, [&] {
        const bool had_errors = Field<int>(errors, kErrorCount) != 0;
        void* old_path = nullptr;
        entries::CopyString(&old_path, Part(kPath));
        // 最后一个参数是要不要写“打开着哪些页”，不写的后果见 OpenPageTail。
        guard::Finally([&] { saved = entries::SaveProject(kProject, path.c_str(), 1) == 1; },
                       [&] {
                           entries::AssignString(Part(kPath), &old_path);
                           entries::FreeString(&old_path);
                           // 留着的话，用户的下一个操作会弹出“保存程序失败”。
                           if (!had_errors && Field<int>(errors, kErrorCount) != 0) {
                               entries::ClearErrors(errors);
                           }
                       });
    });
    return saved;
}

Image ExportImage() {
    HGLOBAL memory = nullptr;
    std::uint32_t page = 0;
    Export("导出工程", false, [&] {
        memory = entries::SerializeProject(kProject);
        const Table assemblies(Part(kAssemblies));
        for (std::uint32_t i = 0; i < assemblies.count && page == 0; ++i) {
            page = IsShown(assemblies.object(i)) ? assemblies.ids[i] : 0;
        }
    });
    if (!memory) {
        throw Error(Reason::kFailed, "IDE 导出工程失败");
    }
    return Image(memory, page);
}

}  // namespace project
