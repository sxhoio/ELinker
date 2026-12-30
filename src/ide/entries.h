#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ide/guard.h"
#include "ide/ide_version.h"

// 易语言主程序的内部入口，写的是 5.95 的地址，别的版本由 ide_version 换算。
// 主程序没有重定位表，地址是固定的。Check() 没有发现问题之前，这里的任何入口都不能调用。
namespace entries {

// IDE 的字节缓冲区。内存来自 IDE 自己的池，只能用 FreeBuffer 释放。
struct Buffer {
    void* vtable;
    void* pool;
    char* data;
    std::uint32_t capacity;
    std::uint32_t length;
};
static_assert(sizeof(Buffer) == 0x14);

// 取文本的函数名义上要一个编辑器对象，实际只读这些字段，所以不用打开页。
struct PageView {
    std::byte unused[0x3C];
    std::uint32_t type;
    const void* data_types;
    const void* global_vars;
    const void* dll_commands;
    const void* form;
    const void* constants;
    const void* assembly;
    std::uint32_t extra;
    const void* project;
};
static_assert(sizeof(PageView) == 0x60);

// 解析文本得到的文本包，和工程对象是同一个类。
struct Package {
    alignas(4) std::byte raw[0x36C];
};

// ---------------------------------------------------------------- 读取

// 取一页的行数。
inline const auto GetRowCount = reinterpret_cast<int(__thiscall*)(PageView*)>(ide_version::Moved(0x4CCCB0));
// 把第 first 到 last 行的文本追加到缓冲区。
inline const auto FormatRows =
    reinterpret_cast<void(__thiscall*)(PageView*, int first, int last, Buffer*, int flags)>(ide_version::Moved(0x49A140));
inline const auto InitBuffer = reinterpret_cast<Buffer*(__thiscall*)(Buffer*)>(ide_version::Moved(0x4918B0));
inline const auto FreeBuffer = reinterpret_cast<void(__thiscall*)(Buffer*)>(ide_version::Moved(0x491AB0));
// 把工程序列化到内存，返回归调用者所有的 HGLOBAL，失败返回空。
inline const auto SerializeProject = reinterpret_cast<void*(__thiscall*)(const void* project)>(ide_version::Moved(0x464050));
// 把工程存成文件，和用户存盘时相同，有密码就加密。path 是系统代码页的路径，view 为 1 时连打开着哪些页也存进去。
// 返回 1 表示成功，这时工程的路径也变成了 path；失败时往错误列表里加一条。
inline const auto SaveProject = reinterpret_cast<int(__thiscall*)(void* project, const char* path, int view)>(ide_version::Moved(0x458020));
// 执行一条不针对编辑器的命令，菜单和官方的 NES_RUN_FUNC 都走它。命令的编号和官方功能号相同，flags 照菜单传 0xF。
// 返回 1 只表示归它管，不表示做成了。
inline const auto RunHostCommand =
    reinterpret_cast<int(__thiscall*)(void* host, int command, int flags, void*, void*)>(ide_version::Moved(0x46A390));
// 清空错误列表。
inline const auto ClearErrors = reinterpret_cast<void(__thiscall*)(void* errors)>(ide_version::Moved(0x486BF0));

// ---------------------------------------------------------------- 解析文本

// 追加内容，返回 0 表示内存不足。
inline const auto AppendBuffer = reinterpret_cast<int(__thiscall*)(Buffer*, const void* data, int size)>(ide_version::Moved(0x492170));
inline const auto InitPackage = reinterpret_cast<Package*(__thiscall*)(Package*)>(ide_version::Moved(0x40E5E0));
inline const auto FreePackage = reinterpret_cast<void(__thiscall*)(Package*)>(ide_version::Moved(0x401F70));
// 解析以 0 结尾的文本，会改写缓冲区。认不出的内容不报错。
inline const auto ParseText = reinterpret_cast<int(__thiscall*)(Package*, Buffer* text)>(ide_version::Moved(0x4D59B0));
// 把 source 的 count 条记录复制到记录集合末尾。
inline const auto AppendRecords =
    reinterpret_cast<void(__thiscall*)(void* records, const void* source, int first, int count)>(ide_version::Moved(0x4E7380));
inline const auto DestroySub = reinterpret_cast<void(__thiscall*)(void* sub)>(ide_version::Moved(0x40F4E0));
inline const auto Delete = reinterpret_cast<void(__cdecl*)(void*)>(ide_version::Moved(0x5BD402));
inline const auto RemoveFromArray = reinterpret_cast<void(__thiscall*)(void* array, int index, int count)>(ide_version::Moved(0x5BB445));

// ---------------------------------------------------------------- 编辑器

inline const auto SelectRows = reinterpret_cast<void(__thiscall*)(void* editor, int first, int last)>(ide_version::Moved(0x4C76C0));
// 删除选中的行，再把文本包插入光标处。package 为空时只删除。after 为 1 时插在光标所在的变量后面。
// IDE 自己粘贴时调用外层的 0x496E40，它随后还要花约 3 毫秒同步支持库；我们不增减支持库，用不着。
inline const auto ReplaceSelection =
    reinterpret_cast<void(__thiscall*)(void* editor, Package*, int after, int overwrite, int from_text)>(ide_version::Moved(0x496E70));
inline const auto ClearSelection =
    reinterpret_cast<void(__thiscall*)(void* editor, void* layout, int all, int redraw)>(ide_version::Moved(0x4C73C0));
// 光标超出末行时移回来，并按所在行校正字符位置。
inline const auto FixCaret = reinterpret_cast<void(__thiscall*)(void* editor, void* layout)>(ide_version::Moved(0x4D0FA0));
inline const auto MoveCaret =
    reinterpret_cast<void(__thiscall*)(void* editor, int row, int column, int, int, int)>(ide_version::Moved(0x4C63E0));
// vertical 为 1 时返回显示在最上面的行，为 0 时返回水平滚动位置。
inline const auto GetScroll = reinterpret_cast<int(__thiscall*)(void* editor, int vertical)>(ide_version::Moved(0x4B5BD0));
inline const auto ScrollToRow = reinterpret_cast<void(__thiscall*)(void* editor, int row)>(ide_version::Moved(0x4C7340));
// IDE 创建页的函数。我们不调用它，只照它的步骤做，所以也要核对。
inline const auto CreatePage = reinterpret_cast<void*(__thiscall*)(void* host, void*, int, void*, int)>(ide_version::Moved(0x403190));
inline const auto SetPageTitle = reinterpret_cast<void(__thiscall*)(void* host, void* document)>(ide_version::Moved(0x403320));
// 以下几个是 IDE 编辑命令里真正做事的函数。不走命令分发，因为它结束时总会提交撤销事务。
// 在空的数据类型页、DLL 命令页里插入一个空项。
inline const auto InsertDataType = reinterpret_cast<void(__thiscall*)(void* editor)>(ide_version::Moved(0x4A50C0));
inline const auto InsertDllCommand = reinterpret_cast<void(__thiscall*)(void* editor)>(ide_version::Moved(0x4A51A0));
// 屏蔽选中的语句，mask 为 0 时取消屏蔽。
inline const auto MaskStatements = reinterpret_cast<void(__thiscall*)(void* editor, int mask)>(ide_version::Moved(0x511B50));
// 检查一条还是原文的语句，把它转成正式语句，和用户离开这一行时一样。
inline const auto CheckStatement =
    reinterpret_cast<int(__thiscall*)(void* editor, int row, int column, int, int)>(ide_version::Moved(0x4D0420));
// 一条语句的数据长度，包括开头的标记字节。
inline const auto GetStatementSize = reinterpret_cast<int(__cdecl*)(const void* statement)>(ide_version::Moved(0x4CB5C0));
// 把子程序代码里 offset 处的语句换成 statement 里的数据，并记入撤销。sub_id 为 0 时由它自己查。
inline const auto ReplaceStatement =
    reinterpret_cast<void(__cdecl*)(std::uint32_t sub_id, void* sub, int offset, Buffer* statement)>(ide_version::Moved(0x4CEB70));

// 按代码重建子程序的各个索引：行、流程块、引用。offset 不大于 0 时全部重建。
inline const auto RebuildIndexes = reinterpret_cast<int(__thiscall*)(void* sub, int offset)>(ide_version::Moved(0x4EBE10));

// ---------------------------------------------------------------- 改名

// IDE 的 CString，对象本身就是一个指针。text 要以 0 结尾。
inline const auto InitString = reinterpret_cast<void*(__thiscall*)(void* string, const char* text)>(ide_version::Moved(0x5BC48F));
inline const auto CopyString = reinterpret_cast<void*(__thiscall*)(void* string, const void* source)>(ide_version::Moved(0x5BC196));
inline const auto FreeString = reinterpret_cast<void(__thiscall*)(void* string)>(ide_version::Moved(0x5BC421));
inline const auto AssignString = reinterpret_cast<void*(__thiscall*)(void* string, const void* source)>(ide_version::Moved(0x5BC55A));
// 用户在界面上改完一格以后，IDE 用下面两个函数写入名称，编号不变，并记入撤销。cell 是格子的编号。
// 改对象的名称。常量也用它，这时 object 是记录集合。
inline const auto SetObjectName =
    reinterpret_cast<void(__cdecl*)(int cell, void* object, std::uint32_t id, const void* name)>(ide_version::Moved(0x50CA50));
// 改记录集合里一个变量、参数或成员的名称。owner 是它所在的声明的编号。
inline const auto SetVarNameEntry = reinterpret_cast<void(__cdecl*)(int cell, void* records, std::uint32_t owner, std::uint32_t id,
                                                                    const void* name)>(ide_version::Moved(0x50CE90));
inline void SetVarName(int cell, void* records, std::uint32_t owner, std::uint32_t id, const void* name) {
    // 补丁包的那份参数相同，但是由它自己清栈。
    if (ide_version::Current() == ide_version::Id::k593Patched) {
        reinterpret_cast<void(__stdcall*)(int, void*, std::uint32_t, std::uint32_t, const void*)>(SetVarNameEntry)(cell, records, owner,
                                                                                                                 id, name);
        return;
    }
    SetVarNameEntry(cell, records, owner, id, name);
}
// 改“失效编号 → 名称”对照表里的名称，并记入撤销。place 是一串指针，只用到指向工程的那个：第 4 个，
// 补丁包的那份是第 24 个（它要的是编辑器对象，工程在 +0x5C）。
inline const auto SetLostName =
    reinterpret_cast<void(__thiscall*)(const void* const* place, std::uint32_t id, const char* name)>(ide_version::Moved(0x50D8A0));
// 这两个和上面的一样，但不记撤销。
inline const auto SetRecordName =
    reinterpret_cast<int(__thiscall*)(void* records, std::uint32_t id, const char* name)>(ide_version::Moved(0x4E6BA0));
inline const auto SetLostNameQuietly =
    reinterpret_cast<void(__thiscall*)(void* table, std::uint32_t id, const char* name)>(ide_version::Moved(0x4F1080));
// IDE 接不接受这个名称。
inline const auto IsValidName =
    reinterpret_cast<int(__cdecl*)(const char* name, const char** end, int, int, int, int)>(ide_version::Moved(0x503860));
// 检查写在子程序里的一条语句。parsed 不为空时只把结果放进去，不改动工程；quiet 为 1 时出错不提示。返回 0 表示有错。
inline const auto CheckText = reinterpret_cast<int(__cdecl*)(std::uint32_t sub_id, void* sub, int offset, const char* text, int quiet,
                                                             Buffer* parsed, void* error, void* formatted, int, int, int, int,
                                                             int)>(ide_version::Moved(0x4D0290));
// 子程序代码里 offset 处的语句的文字，写入一个 CString。
inline const auto GetStatementText = reinterpret_cast<int(__thiscall*)(void* sub, int offset, void* text)>(ide_version::Moved(0x4ECD90));
// 按完全相同的写法找一个数据类型：基本类型、工程里的类型和类、支持库的类型，返回编号，没有时为 0。
// except 是不算在内的类，loaded 为 1 时在加载了的支持库里找，any 为 1 时不管条件编译。
inline const auto FindTypeEntry =
    reinterpret_cast<std::uint32_t(__thiscall*)(const void* project, const char* name, std::uint32_t except, int loaded, int filter,
                                                int any)>(ide_version::Moved(0x462890));
inline std::uint32_t FindType(const void* project, const char* name, std::uint32_t except, int loaded, int filter, int any) {
    // 补丁包的那份还没有条件编译，少最后两个参数。多传的话栈会错位，IDE 当场崩溃。
    if (ide_version::Current() == ide_version::Id::k593Patched) {
        return reinterpret_cast<std::uint32_t(__thiscall*)(const void*, const char*, std::uint32_t, int)>(FindTypeEntry)(
            project, name, except, loaded);
    }
    return FindTypeEntry(project, name, except, loaded, filter, any);
}
// 设置一个变量、参数或成员的类型，并记入撤销。unknown 为 1 表示类型只有名称，还没有认出来。cell 是格子的编号。
inline const auto SetVarType = reinterpret_cast<void*(__cdecl*)(int cell, void* records, std::uint32_t owner, std::uint32_t id,
                                                                std::uint32_t type, int unknown)>(ide_version::Moved(0x50D510));
// 设置子程序（cell 是 687）或 DLL 命令（52）的返回类型，并记入撤销。
inline const auto SetReturnType = reinterpret_cast<void*(__cdecl*)(int cell, void* object, std::uint32_t id, std::uint32_t type,
                                                                   int unknown)>(ide_version::Moved(0x50D2E0));
// 设置类的基类编号（0xFFFFFFFF 表示默认基类），并记入撤销。
inline const auto SetBaseClass =
    reinterpret_cast<void(__cdecl*)(void* assembly, std::uint32_t id, std::uint32_t base_id)>(ide_version::Moved(0x50D710));
// 让打开着的页重算布局并重画。type 是只刷新哪种页，0 表示全部。
inline const auto RefreshEditors = reinterpret_cast<void(__thiscall*)(void* host, int type, void* object, int, int)>(ide_version::Moved(0x4097E0));
// 刷新主框架里的属性表。designer 是要显示的设计器，为空时清空。
inline const auto RefreshPropertyPane = reinterpret_cast<void(__thiscall*)(void* pane, void* designer, int)>(ide_version::Moved(0x523C70));
// 程序树等空闲时重建。
inline const auto MarkTreeChanged = reinterpret_cast<void(__thiscall*)(void* host)>(ide_version::Moved(0x469AD0));

// ---------------------------------------------------------------- 撤销

inline void* const kUndo = reinterpret_cast<void*>(ide_version::Moved(0x676258));
// 开始和提交撤销事务，view 是编辑器的视图状态。没有改动时提交等于放弃。
inline const auto BeginUndo = reinterpret_cast<void(__thiscall*)(void* undo, Buffer* view)>(ide_version::Moved(0x50BE60));
inline const auto CommitUndo = reinterpret_cast<void(__thiscall*)(void* undo, Buffer* view)>(ide_version::Moved(0x50BF30));
// 撤销（undo 为 1）或重做一步。quiet 为 1 时只还原数据，不恢复光标，也不打开或切换页。
inline const auto StepUndo = reinterpret_cast<void(__thiscall*)(void* host, int undo, int quiet)>(ide_version::Moved(0x4AE040));

// ---------------------------------------------------------------- 核对

struct Entry {
    const char* name;
    const void* address;
    std::string_view signature;  // 空格分隔的十六进制字节，?? 不比较
    // 0 表示开头不能变。否则允许开头是别的插件挂钩写的跳转，值是被它换掉的几条指令一共多少字节，不少于 5。
    int hook_size = 0;
    // 有的 e.exe 被“增强补丁”直接改过文件：开头换成跳转，跳到文件里新加的代码，后面用 nop 填。
    // 值是这时被换掉的几条指令一共多少字节，0 表示和 hook_size 相同。跳到别处的不算。
    int patch_size = 0;
    // 里面调用系统函数的“call [导入表]”，可以被这种补丁换成“call e.exe 里的函数”加一个 nop，长度不变。
    bool patched_calls = false;
    // 只在打了增强补丁的 e.exe 上核对。
    bool patched_only = false;
    // 这里是一条 call，只有换成主程序里别的函数才算不符，别的插件可以随便挂。
    bool call_site = false;
};

struct CheckResult {
    std::string problem;  // 哪里不符、是谁改的、怎么办，给用户看。空表示都能用
    std::string hooked;   // 被挂了钩子但不影响使用的入口，写日志用。没有就为空
};

// 逐个核对上面的入口，以及源码其他地方写死的主程序地址。文字都是 UTF-8。
CheckResult Check();
CheckResult Check(std::span<const Entry> entries);
// Check() 核对的那张表。
std::span<const Entry> Table();
// 第一个不符的字节的位置，全部一致返回 npos。
std::size_t Compare(const Entry& entry);
// entry 的地址已经换算过，把特征码也换成当前版本的。
Entry ForThisIde(Entry entry);
// 5.95 以外的版本用：表里的这一处是不是和预期完全相同，被挂了钩子也算不同。参数是 5.95 的地址。
bool Unchanged(std::uintptr_t address_595);

// ---------------------------------------------------------------- 增强补丁

inline constexpr char kSwapFailed[] = "不能临时换回原版的代码";
// 换回原版的字节是不是失败过，问过就清掉。异常经过 guard::Run 只剩异常码，报错的地方靠它说清原因。
bool TakeSwapFailure();

// 把补丁改过的几处临时换回原版的字节，Restore 时再换回补丁的。只换跳到 e.exe 自己的，原版的 e.exe 上什么都不做；
// 别的插件挂的钩子也不动，后面的代码和 entries 对不上的也不动。被换掉的是开头 patch_size 个字节。只能在主线程用。
class OriginalCode {
public:
    explicit OriginalCode(std::span<const Entry> entries);  // 改不了就抛 std::runtime_error，此时都已还原
    ~OriginalCode() { Restore(); }
    OriginalCode(const OriginalCode&) = delete;
    OriginalCode& operator=(const OriginalCode&) = delete;
    void Restore();

    // 执行 work 期间生效。访问违规经过时析构函数不执行，所以用 Finally。
    template <class Work>
    static void During(std::span<const Entry> entries, Work work) {
        OriginalCode code(entries);
        guard::Finally(std::move(work), [&code] { code.Restore(); });
    }

private:
    struct Site {
        unsigned char* code;
        std::size_t size;
        unsigned long protect;
        std::array<unsigned char, 16> patched;  // 补丁的字节
    };
    std::vector<Site> sites_;
};

// 补丁在检查语句时会先改写文字（文本里的引号自动转成用“#引号”拼接、转换表情、补上省略的参数），写进工程的就不是我们给的内容了。
// 凡是我们让 IDE 检查语句的地方（CheckText、CheckStatement、MaskStatements、编译）都要包在里面，范围只到那一次调用，
// 用户自己打字、自己编译时补丁照常工作。
std::span<const Entry> CheckingCode();
template <class Work>
void WithOriginalCheck(Work work) {
    OriginalCode::During(CheckingCode(), std::move(work));
}

}  // namespace entries
