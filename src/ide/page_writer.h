#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "function_ref.h"
#include "ide/project.h"

namespace entries {
struct Buffer;
struct Package;
}

// 修改 IDE 里的一页，不经过剪贴板，也不切换界面。只动有变化的地方：
//   只改了语句的子程序，在原处换掉那几条语句，子程序和变量的编号不变；
//   名称、参数或局部变量有变化的子程序，等同于用户选中它、删掉、再粘贴新的，没改的语句沿用原来的数据；
//   其他子程序、断点和别处对它们的引用都不受影响。
// 工具层不要直接用它，用 workspace.h。
namespace project {

// 要写入的子程序里的一行语句。
struct CodeLine {
    int source_sub = -1;   // 和去掉的第几个子程序
    int source_line = -1;  // 的第几行语句相同，可以沿用它的数据。都从 0 数，-1 表示是新写的
    bool blank = false;
    bool masked = false;   // 被屏蔽的流程语句
};

// 要写入的一个子程序。
struct SubChange {
    int old = -1;            // 由去掉的第几个改来，-1 表示是新加的
    int old_lines = 0;       // 原来有几行语句
    bool in_place = false;   // 声明、参数和局部变量都没有变，只要换语句
    bool unchanged = false;  // 完全没有变，只是夹在有变化的子程序中间
    std::vector<CodeLine> lines;
    std::size_t text_begin = 0;  // 在 BlockChange::text 里的位置
    std::size_t text_size = 0;
};

// 一处替换：从第 first 个（从 0 数）开始去掉 removed 个声明，换成 text 里的 added 个。
struct BlockChange {
    int first = 0;
    int removed = 0;
    int added = 0;
    std::string text;  // GBK，以 \r\n 分行
    // IDE 的解析器不认被屏蔽的流程语句，所以 text 里写成没屏蔽的，写入后再屏蔽。
    // 这里是它们在 text 的全部流程语句里排第几，从 0 数起。
    std::vector<int> masked;
    std::vector<SubChange> subs;                  // 代码页：text 里的每个子程序
    std::vector<std::pair<int, int>> by_address;  // 数据类型：第几个类型的第几个成员是“传址”，IDE 的解析器会丢掉它
    bool empty() const { return removed == 0 && added == 0; }
};

// “.程序集”行的改动（名称走 rename_item，不在这里改）。字段都是 GBK。
struct HeadChange {
    bool change_base = false;
    bool change_public = false;
    bool change_remark = false;
    std::string base;    // 空串表示默认基类（0xFFFFFFFF）
    bool is_public = false;
    std::string remark;
    bool empty() const { return !change_base && !change_public && !change_remark; }
};

struct PageChange {
    int var_count = 0;    // 改动前程序集变量的个数，只用于代码页
    int block_count = 0;  // 改动前子程序、数据类型、DLL 命令或全局变量的个数
    HeadChange head;
    BlockChange vars;
    BlockChange blocks;
    // 希望得到的整页内容里，分隔用的空行有几个不在该在的地方：第 first 行的应该在第 second 行后面。见 code_text::MoveBlanks。
    std::vector<std::pair<int, int>> moved;
    bool empty() const { return head.empty() && vars.empty() && blocks.empty(); }
};

struct WriteResult {
    bool matched;      // false 表示 IDE 得到的内容和 wanted 不同，已经恢复成原来的内容
    std::string text;  // IDE 实际得到的整页内容
    std::vector<std::string> notes;  // 新写的代码用到的名称不止一个时，说明现在指的是哪一个。UTF-8
    bool step_added = false;         // 这次写入实际留下了新的撤销步骤（改动后与原内容相同时会退回，为 false）
};

// 只读核对“.程序集”行改动是否合法（是不是类、基类存不存在、会不会循环继承），dry_run 也会调。
// self_name 不为空时用作本类名称（GBK，例如 edit_code_item 同时改名时检查是否以自己为基类）。
// 返回空串表示合法，否则返回原因（UTF-8）。只能在主线程调用。
std::string CheckPageHead(PageId id, const HeadChange& head, std::string_view self_name = {});

// 只读核对新建类的基类是否合法（存在且无循环继承），在备份与建页前调用。只能在主线程调用。
std::string CheckNewClassBase(std::string_view self_name, std::string_view base_gbk);

// 解析基类名称并检查循环继承，供 page_writer 和 page_manager 共用。只能在 guard::Run 里调用。
// self_id 为 0 表示尚未建出的新类。base_gbk 为空时给出 0xFFFFFFFF。
bool ResolveBaseClass(std::uint32_t self_id, std::string_view self_name, std::string_view base_gbk,
                      std::uint32_t& base_id, std::string& resolved_name, std::string& problem);

// 只能在主线程调用。change 由 code_text::PlanChange 得出，wanted 是希望得到的整页内容（分隔可以不在原处），都是 GBK。
// expected 是调用者以为的当前内容，对不上就抛 kChanged。
// 抛 kBusy、kNoProject、kReadOnly、kNotFound、kChanged、kUnsupported 时页面没有任何改动；
// 抛 kFailed 时可能没能恢复原文，抛 kDisabled 时中途发生了严重错误，都要让用户检查。
// 整个修改是一步撤销，提交后工程变为“已修改”。没打开的页不会被打开，打开着的页保持光标和滚动位置。
// 用户正在里面打字的声明不能换，抛 kBusy；同一页的其他声明可以。他停下几秒没有新动作，就不再算在打字。
// 新写的语句当场检查，名称按完全相同的写法找，IDE 认得的变成正式语句并重新排版，认不得的保持原文；换掉了声明时，
// 别处对它的引用也跟着换。都在同一步撤销里，text 是这以后的内容。
WriteResult WritePage(PageId id, const std::string& expected, const PageChange& change, const std::string& wanted);
// 刚用 AddPage 建好的页，同样检查里面的语句，和新建合成一步撤销。text 是这一页现在的内容。
WriteResult CheckNewPage(PageId id, const std::string& text);

// IDE 的解析器会丢掉子程序开头和结尾的空行。按 source（解析前的文本，GBK）给文本包 package 里的子程序补上。
// 要在并入工程之前、在 guard::Run 里调用。
void RestoreBlankLines(entries::Package& package, const std::string& source);

// 修改工程之前的样子，失败时退回来。每个修改工程的函数开头都建一个，放在 guard::Run 外面，
// 一直留到核对完结果、需要时也退回以后。可以嵌套，例如改名以后接着写入。
//
// IDE 的撤销记录有上限（默认 2 MB）。提交时超过了，就从头部丢掉整步，撤销位置跟着变小，几步里前面的也会丢。
// 所以存在期间先不限制：撤销位置只增不减，我们的每一步都在，能准确地退回。结束时再照 IDE 的办法丢掉多余的。
class UndoPoint {
public:
    UndoPoint();
    ~UndoPoint();
    UndoPoint(const UndoPoint&) = delete;
    UndoPoint& operator=(const UndoPoint&) = delete;

    // 退回到建立的时候，不管提交了几步、有没有提交。用户原来能重做的步骤也还能重做。
    // 要在 guard::Run 里调用。IDE 撤销时不报告失败，所以调用后必须核对内容，才能说已经恢复。
    void Return();
    // guard::Run 返回异常码以后调用：先退回，再抛出 Error，说明有没有恢复。same 核对内容是否和写入前一样。
    // put_back 恢复撤销记录管不到的东西，退回时又出错了也会执行。
    [[noreturn]] void Crashed(const char* action, DWORD code, FunctionRef<bool()> same, FunctionRef<void()> put_back = [] {});
    // 建立时用户正在里面打字的编辑器，没有时为空。
    void* typing() const { return typing_; }

private:
    const int limit_;
    const int position_;
    const int forced_;  // “强制视为已修改”
    std::string redo_;
    void* typing_ = nullptr;
};

// 以下几个给同样要修改工程的模块用，都要在 guard::Run 里调用。

// ELinker 的每一步撤销里都有这样一条没有内容的记录，用来和用户自己改的区分开。
inline constexpr std::uint16_t kOwnMark = 0x7E17;
// 开始一步撤销并留下记号。view 是编辑器的视图状态，可以为空。
void BeginOwnStep(entries::Buffer* view);
// 编辑器里的一行，和读取时的写法相同，不带行首行尾的空格。
std::string RowText(void* editor, int row);

}  // namespace project
