#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

// 易语言 5.95 主程序的内部入口。
// 主程序没有重定位表，地址是固定的。Mismatch() 返回空之前，这里的任何入口都不能调用。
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
inline const auto GetRowCount = reinterpret_cast<int(__thiscall*)(PageView*)>(0x4CCCB0);
// 把第 first 到 last 行的文本追加到缓冲区。
inline const auto FormatRows =
    reinterpret_cast<void(__thiscall*)(PageView*, int first, int last, Buffer*, int flags)>(0x49A140);
inline const auto InitBuffer = reinterpret_cast<Buffer*(__thiscall*)(Buffer*)>(0x4918B0);
inline const auto FreeBuffer = reinterpret_cast<void(__thiscall*)(Buffer*)>(0x491AB0);
// 把工程序列化到内存，返回归调用者所有的 HGLOBAL，失败返回空。
inline const auto SerializeProject = reinterpret_cast<void*(__thiscall*)(const void* project)>(0x464050);

// ---------------------------------------------------------------- 解析文本

// 追加内容，返回 0 表示内存不足。
inline const auto AppendBuffer = reinterpret_cast<int(__thiscall*)(Buffer*, const void* data, int size)>(0x492170);
inline const auto InitPackage = reinterpret_cast<Package*(__thiscall*)(Package*)>(0x40E5E0);
inline const auto FreePackage = reinterpret_cast<void(__thiscall*)(Package*)>(0x401F70);
// 解析以 0 结尾的文本，会改写缓冲区。认不出的内容不报错。
inline const auto ParseText = reinterpret_cast<int(__thiscall*)(Package*, Buffer* text)>(0x4D59B0);
// 把 source 的 count 条记录复制到记录集合末尾。
inline const auto AppendRecords =
    reinterpret_cast<void(__thiscall*)(void* records, const void* source, int first, int count)>(0x4E7380);
inline const auto DestroySub = reinterpret_cast<void(__thiscall*)(void* sub)>(0x40F4E0);
inline const auto Delete = reinterpret_cast<void(__cdecl*)(void*)>(0x5BD402);
inline const auto RemoveFromArray = reinterpret_cast<void(__thiscall*)(void* array, int index, int count)>(0x5BB445);

// ---------------------------------------------------------------- 编辑器

inline const auto SelectRows = reinterpret_cast<void(__thiscall*)(void* editor, int first, int last)>(0x4C76C0);
// 删除选中的行，再把文本包插入光标处。package 为空时只删除。after 为 1 时插在光标所在的变量后面。
// IDE 自己粘贴时调用外层的 0x496E40，它随后还要花约 3 毫秒同步支持库；我们不增减支持库，用不着。
inline const auto ReplaceSelection =
    reinterpret_cast<void(__thiscall*)(void* editor, Package*, int after, int overwrite, int from_text)>(0x496E70);
inline const auto ClearSelection =
    reinterpret_cast<void(__thiscall*)(void* editor, void* layout, int all, int redraw)>(0x4C73C0);
// 光标超出末行时移回来，并按所在行校正字符位置。
inline const auto FixCaret = reinterpret_cast<void(__thiscall*)(void* editor, void* layout)>(0x4D0FA0);
inline const auto MoveCaret =
    reinterpret_cast<void(__thiscall*)(void* editor, int row, int column, int, int, int)>(0x4C63E0);
// vertical 为 1 时返回显示在最上面的行，为 0 时返回水平滚动位置。
inline const auto GetScroll = reinterpret_cast<int(__thiscall*)(void* editor, int vertical)>(0x4B5BD0);
inline const auto ScrollToRow = reinterpret_cast<void(__thiscall*)(void* editor, int row)>(0x4C7340);
// IDE 创建页的函数。我们不调用它，只照它的步骤做，所以也要核对。
inline const auto CreatePage = reinterpret_cast<void*(__thiscall*)(void* host, void*, int, void*, int)>(0x403190);
inline const auto SetPageTitle = reinterpret_cast<void(__thiscall*)(void* host, void* document)>(0x403320);
// 以下几个是 IDE 编辑命令里真正做事的函数。不走命令分发，因为它结束时总会提交撤销事务。
// 在空的数据类型页、DLL 命令页里插入一个空项。
inline const auto InsertDataType = reinterpret_cast<void(__thiscall*)(void* editor)>(0x4A50C0);
inline const auto InsertDllCommand = reinterpret_cast<void(__thiscall*)(void* editor)>(0x4A51A0);
// 屏蔽选中的语句，mask 为 0 时取消屏蔽。
inline const auto MaskStatements = reinterpret_cast<void(__thiscall*)(void* editor, int mask)>(0x511B50);
// 检查一条还是原文的语句，把它转成正式语句，和用户离开这一行时一样。
inline const auto CheckStatement =
    reinterpret_cast<int(__thiscall*)(void* editor, int row, int column, int, int)>(0x4D0420);
// 一条语句的数据长度，包括开头的标记字节。
inline const auto GetStatementSize = reinterpret_cast<int(__cdecl*)(const void* statement)>(0x4CB5C0);
// 把子程序代码里 offset 处的语句换成 statement 里的数据，并记入撤销。sub_id 为 0 时由它自己查。
inline const auto ReplaceStatement =
    reinterpret_cast<void(__cdecl*)(std::uint32_t sub_id, void* sub, int offset, Buffer* statement)>(0x4CEB70);

// ---------------------------------------------------------------- 撤销

inline void* const kUndo = reinterpret_cast<void*>(0x676258);
// 开始和提交撤销事务，view 是编辑器的视图状态。没有改动时提交等于放弃。
inline const auto BeginUndo = reinterpret_cast<void(__thiscall*)(void* undo, Buffer* view)>(0x50BE60);
inline const auto CommitUndo = reinterpret_cast<void(__thiscall*)(void* undo, Buffer* view)>(0x50BF30);
// 撤销（undo 为 1）或重做一步。quiet 为 1 时只还原数据，不恢复光标，也不打开或切换页。
inline const auto StepUndo = reinterpret_cast<void(__thiscall*)(void* host, int undo, int quiet)>(0x4AE040);

// 逐个核对上面入口的机器码。全部一致返回空，否则说明第一处不符（UTF-8）。
std::string Mismatch();

}  // namespace entries
