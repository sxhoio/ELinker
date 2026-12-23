#include "ide/project.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <utility>

#include "ide/access.h"
#include "ide/code_text.h"
#include "ide/entries.h"
#include "ide_info.h"

namespace project {

using Reason = Error::Reason;

namespace access {
namespace {

constexpr std::uintptr_t kMainFrame = 0x67602C;  // 主框架对象指针，对象的 +0x1C 是窗口句柄
constexpr std::uintptr_t kPreviewForm = 0x675F84;
constexpr std::uintptr_t kStaticCompiling = 0x676190;
constexpr std::uintptr_t kPackageCompiling = 0x67615C;

std::atomic<bool> g_enabled = false;
bool g_corrupted = false;  // 这两项只在主线程使用
bool g_from_main_loop = false;

}  // namespace

void Fail(const char* action, DWORD code, bool fatal) {
    ClearBusyFlags();
    char message[200];
    if (code == guard::kCppException && !fatal) {
        std::snprintf(message, sizeof(message), "%s时 IDE 报告了错误，可能是内存不足", action);
        throw Error(Reason::kFailed, message);
    }
    // 内存访问出错，说明数据和预期不同或已经损坏，继续调用只会更糟。
    g_corrupted = true;
    std::snprintf(message, sizeof(message), "%s时发生严重错误（0x%08lX），已停用读写功能。请保存工程并重新启动易语言",
                  action, code);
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
        throw Error(Reason::kDisabled, "之前发生过严重错误，读写功能已停用。请保存工程并重新启动易语言");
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
    constexpr std::uintptr_t kAfterForward = 0x5BE076;   // _AfxActivationWndProc 里 CallWindowProcA 的返回地址
    constexpr std::uintptr_t kAfterDispatch = 0x5C1917;  // PumpMessage 里 DispatchMessageA 的返回地址
    constexpr std::uintptr_t kAfterPump = 0x47DC12;      // Run 里 PumpMessage 的返回地址
    constexpr int kPumpSlots = 4;  // 两个返回地址相隔：消息参数、保存的 edi、保存的 esi
    constexpr std::uintptr_t kCodeBegin = 0x401000;
    constexpr std::uintptr_t kCodeEnd = 0x5F7000;

    access::g_from_main_loop = false;
    void* const* const end = static_cast<void* const*>(reinterpret_cast<const NT_TIB*>(NtCurrentTeb())->StackBase);
    while (frame + 1 + kPumpSlots < end) {
        const auto caller = reinterpret_cast<std::uintptr_t>(frame[1]);
        if (caller >= kCodeBegin && caller < kCodeEnd && caller != kAfterForward) {
            access::g_from_main_loop =
                caller == kAfterDispatch && reinterpret_cast<std::uintptr_t>(frame[1 + kPumpSlots]) == kAfterPump;
            return;
        }
        void* const* const next = static_cast<void* const*>(frame[0]);
        if (next <= frame) {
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
            return position;
        }
    }
    return 0;
}

}  // namespace

const std::string& Enable() {
    static const std::string problem = [] {
        std::string mismatch = entries::Mismatch();
        if (mismatch.empty()) {
            g_enabled = true;
            return mismatch;
        }
        std::string hash;
        try {
            hash = IdeSha256();
        } catch (const std::exception&) {
            hash = "读不出来";
        }
        return "主程序和易语言 5.95 不同，或者被别的插件改过，读写和编译已停用。" + mismatch + "。e.exe 的 SHA-256：" + hash +
               "。请把这段话发给 ELinker 的作者";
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
            const std::string_view name = Text(assembly, 0);
            constexpr std::uint32_t kHidden = 2;
            if (name.empty() || Field<std::uint32_t>(assembly, 8) & kHidden) {
                continue;  // 程序树也不显示
            }
            pages.push_back({{PageType::kCode, assemblies.ids[i]}, std::string(name),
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
        throw Error(Reason::kReadOnly, "IDE 正在调试运行，请先结束运行再修改");
    }
    if (Field<int>(kProject, kReadOnly) == 1) {
        throw Error(Reason::kReadOnly, "工程处于只读状态，请让用户在 IDE 里取消只读后再修改");
    }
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
    constexpr int kShift = 16;
    static std::uint32_t last = 0;  // 重新加载 ELinker 后从 0 数起，所以先看工程里已有的
    auto& flags = Field<std::uint32_t>(kProject, kFlags);
    if (const std::uint32_t number = flags >> kShift) {
        last = number;
    } else {
        flags |= ++last << kShift;
    }
    return {last};
}

Image::Image(HGLOBAL memory) : memory_(memory) {
    const char* data = static_cast<const char*>(GlobalLock(memory_));
    bytes_ = {data, data ? ImageSize(data, GlobalSize(memory_)) : 0};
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
    : memory_(std::exchange(other.memory_, nullptr)), bytes_(std::exchange(other.bytes_, {})) {}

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
    void* const errors = reinterpret_cast<void*>(0x6761A0);
    constexpr std::size_t kErrorCount = 0x08;
    bool saved = false;
    Export("备份工程", true, [&] {
        const bool had_errors = Field<int>(errors, kErrorCount) != 0;
        void* old_path = nullptr;
        entries::CopyString(&old_path, Part(kPath));
        guard::Finally([&] { saved = entries::SaveProject(kProject, path.c_str(), 0) == 1; },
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
    Export("导出工程", false, [&] { memory = entries::SerializeProject(kProject); });
    if (!memory) {
        throw Error(Reason::kFailed, "IDE 导出工程失败");
    }
    return Image(memory);
}

}  // namespace project
