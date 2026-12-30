#pragma once

#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <string_view>
#include <utility>

#include "ide/guard.h"
#include "ide/ide_version.h"
#include "ide/project.h"

// src/ide 内部共用：读取 IDE 的数据，保护对 IDE 的调用。只能在主线程使用。
//
namespace project::access {

// address 是 5.95 的地址。
template <class T>
T& At(std::uintptr_t address) {
    return *reinterpret_cast<T*>(ide_version::Moved(address));
}

template <class T>
T& Field(const void* object, std::size_t offset) {
    return *reinterpret_cast<T*>(reinterpret_cast<std::uintptr_t>(object) + offset);
}

void* const kHost = reinterpret_cast<void*>(ide_version::Moved(0x6756E0));
void* const kProject = reinterpret_cast<void*>(ide_version::Moved(0x6757A0));

// 工程对象里的偏移。解析文本得到的“文本包”是同一个类，偏移相同。
constexpr std::size_t kFileType = 0x10;       // 1 = 普通源程序
constexpr std::size_t kLibraries = 0xF8;      // 字符串数组
inline const std::size_t kLooseBlocks = ide_version::ProjectField(0x1F4);   // 仅文本包：没有归属的语句块，指针数组
inline const std::size_t kDataTypes = ide_version::ProjectField(0x228);     // 对象表
inline const std::size_t kGlobalVars = ide_version::ProjectField(0x244);    // 记录集合
inline const std::size_t kSubs = ide_version::ProjectField(0x264);          // 对象表
inline const std::size_t kAssemblies = ide_version::ProjectField(0x280);    // 对象表
inline const std::size_t kDllCommands = ide_version::ProjectField(0x29C);   // 对象表
inline const std::size_t kForms = ide_version::ProjectField(0x2B8);         // 对象表
inline const std::size_t kConstants = ide_version::ProjectField(0x2D4);     // 记录集合
inline const std::size_t kFlags = ide_version::ProjectField(0x338);         // 位 0 = 有工程
inline const std::size_t kPath = ide_version::ProjectField(0x33C);
inline const std::size_t kPassword = ide_version::ProjectField(0x348);
inline const std::size_t kDebugState = ide_version::ProjectField(0x350);    // 0 = 没有调试
inline const std::size_t kReadOnly = ide_version::ProjectField(0x354);      // 1 = 只读
inline const std::size_t kForceModified = ide_version::ProjectField(0x358);
inline const std::size_t kSavedUndoPosition = ide_version::ProjectField(0x35C);

constexpr std::uintptr_t kParsing = 0x682660;          // 1 = IDE 正在解析文本
constexpr std::uintptr_t kQuiet = 0x676194;            // 1 = IDE 正在安静地检查语句：不提示错误，有几个相符时也不弹框，取第一个
constexpr std::uintptr_t kExporting = 0x67534C;         // 1 = IDE 正在导出工程，这时写出的程序集少一个字段
constexpr std::uintptr_t kUndoTransaction = 0x67625C;  // -1 = 没有打开的事务
constexpr std::uintptr_t kUndoPosition = 0x676260;

inline void* Part(std::size_t offset) {
    return static_cast<std::byte*>(kProject) + offset;
}

// IDE 用的 CString：指针直接指向文本，长度在文本前面 8 字节处。
inline std::string_view Text(const void* object, std::size_t offset) {
    const char* text = Field<const char*>(object, offset);
    return {text, Field<std::uint32_t>(text - 8, 0)};
}

// 对象表：前面是 count 个编号，后面是 count 个对象指针。
struct Table {
    explicit Table(const void* table) {
        const auto bytes = Field<std::uint32_t>(table, 0x18);
        count = bytes / 8;
        ids = bytes ? Field<const std::uint32_t*>(table, 0x10) : nullptr;
    }
    void* object(std::uint32_t index) const { return reinterpret_cast<void*>(ids[count + index]); }
    void* find(std::uint32_t id) const {
        for (std::uint32_t i = 0; i < count; ++i) {
            if (ids[i] == id) {
                return object(i);
            }
        }
        return nullptr;
    }
    std::uint32_t count;
    const std::uint32_t* ids;
};

// 记录集合里的记录个数。
inline int RecordCount(const void* records) {
    return Field<int>(records, 0x04);
}

// 用户在“系统配置”里选的名称输入方式：默认按拼音或首拼匹配，同名的东西有几个时会弹框让人选，检查语句和编译时都一样。
// 设成单引号就只找写法完全相同的，由近到远：局部变量、参数、程序集变量、窗口组件、全局变量。
// 存在期间生效，析构时恢复用户的设置。
class ExactNames {
public:
    ExactNames() : saved_(std::exchange(At<char>(kInputMode), '\'')) {}
    ~ExactNames() { At<char>(kInputMode) = saved_; }
    ExactNames(const ExactNames&) = delete;
    ExactNames& operator=(const ExactNames&) = delete;

private:
    static constexpr std::uintptr_t kInputMode = 0x67555C;
    const char saved_;
};

// 现在能不能读取工程。能就什么都不做，不能就抛 Error。
void CheckAccess();
// 不检查状态，直接按文本格式输出一页。要放在 Protect 里；找不到这一页返回 false。
bool FormatPage(PageId id, std::string& text);

// 解析文本、检查语句到一半抛出异常时，IDE 来不及恢复这两个标志：以后会一直以为正在解析，或者替用户做选择。
// guard::Run 返回异常码以后调用。我们开始以前，它们一定都是 0。
inline void ClearBusyFlags() {
    At<int>(kParsing) = 0;
    At<int>(kQuiet) = 0;
}

// 以后不再访问工程，见 CrashedIn。
void MarkCorrupted();

// 把 guard::Run 的异常码变成 Error 抛出。fatal 表示中途失败会留下不一致的数据，以后不能再访问。
[[noreturn]] void Fail(const char* action, DWORD code, bool fatal);

// 执行会接触 IDE 内存或代码的工作。work 里不能抛出 Error，它会被当成 IDE 的异常。
template <class Work>
void Protect(const char* action, Work work, bool fatal = false) {
    if (const DWORD code = guard::Run(std::move(work))) {
        Fail(action, code, fatal);
    }
}

}  // namespace project::access
