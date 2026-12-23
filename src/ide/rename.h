#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ide/guard.h"
#include "ide/project.h"

// 改名，所有用到的地方一起变。工具层不要直接用它，用 workspace.h。
//
// 和 IDE 里手动改名一样，只改名称，编号不变，所以检查过的语句自动显示新名称。还有两种引用不靠编号，要另外改：
//   1. 刚写入、还没检查过的语句，里面只有文字。
//   2. 声明被整个换掉以后，别处引用的还是旧编号，靠“失效编号 → 名称”对照表显示名称，编译时按名称重新关联。
// 名称指向谁由 IDE 自己判断。
// 子程序还有一点不同：编译时不看编号，总按名称重新找，所以改名会影响同名的，见 rename.cpp 里的 CallResolver。
namespace project {

enum class NameKind {
    kAssembly,  // 程序集或类
    kAssemblyVar,
    kSub,
    kParameter,
    kLocal,
    kGlobalVar,
    kDataType,
    kMember,
    kDllCommand,
    kDllParameter,
    kConstant,
    kComponent,  // 窗口里的组件或菜单。page 是窗口，按名称找，index 和 member 不用
    kForm,       // 窗口自己。只改窗口的名称，它的程序集不变
};

// 名称都是 GBK。index 是它在页文本里排第几个同类声明，从 0 数起；程序集固定为 0。
// member 是参数、局部变量或成员在那个声明里排第几个。
struct NameChange {
    PageId page;
    NameKind kind;
    int index;
    int member;
    std::string old_name;
    std::string new_name;
};

// 用来判断读完各页以后工程有没有再被改过。
struct EditState {
    int position;
    std::string recent;  // 撤销记录最后的一段
    bool operator==(const EditState&) const = default;
};
EditState GetEditState();

struct RenamePage {
    PageId id;
    std::string text;  // 改名前的全文
};

struct RenameRequest {
    std::vector<NameChange> changes;  // 几个一起改时，必须属于同一个声明
    std::vector<RenamePage> pages;    // 代码、声明里有这些旧名称的全部页
    EditState state;                  // 读这些页之前的状态
    bool dry_run;
    bool keep_dll_entry;  // DLL 命令没写“库中命令名”时用的是它自己的名称，为 true 时改名后补上原来的
    bool shows_notes = false;  // 调用者会把 notes 交给用户。不会时，要靠说明才能放行的改名也拒绝
    bool moves_last = false;   // 是子程序，改名以后还要换掉它的声明，那样它会排到工程的最后
};

struct RenameOutcome {
    std::vector<std::string> texts;    // 和 pages 一一对应，改名后的全文；dry_run 时是原来的
    std::vector<int> counts;           // 每页改了几处，包括声明自己
    std::vector<std::string> unclear;  // 本来就有错、看不出指向谁的语句，没有改。UTF-8
    std::vector<std::string> notes;    // 改名带来的影响，例如事件不再触发。UTF-8
};

// 只能在主线程调用。整个改名是一步撤销。先在内存里试改并核对，确认全部能改才真正写入，
// 所以抛 kChanged、kBusy、kUnsupported、kNotFound 时工程没有任何改动。kFailed、kDisabled 的含义同 WritePage。
RenameOutcome Rename(const RenameRequest& request);

class UndoPoint;
// 改名以后接着写入失败时用：退回到 point，并核对 pages 都和原来一样，不一样就抛 kFailed。
void UndoRename(UndoPoint& point, const std::vector<RenamePage>& pages);
// 把最近两步撤销合成一步。两步都必须是 ELinker 写入的，否则不动并返回 false。
bool JoinLastSteps();

// ---------------------------------------------------------------- 写入代码以后，让名称都指向该指的东西

// 刚写入、还只有文字的语句。
struct NewCode {
    std::uint32_t sub;
    std::vector<int> offsets;  // 在子程序代码里的位置，从小到大。为空表示全部还是原文的语句
};

struct BindRequest {
    std::vector<NewCode> code;
    std::map<std::uint32_t, std::uint32_t> replaced;  // 声明被换掉、名称没变：旧编号 → 新编号。引用它的语句跟着换
    std::vector<std::string> declared;                // 新加的或换掉的声明的名称，GBK。别处提到它们的原文要重新检查
    std::vector<std::uint32_t> added;                 // 新加的子程序
    std::optional<PageId> typing;                     // 用户正在里面打字的页。那里以前没通过的语句和类型先不动
    // 各个打开着的页里，光标停在用户没打完的语句上：子程序和语句的位置。重新排版会打乱光标，也不动
    std::vector<std::pair<std::uint32_t, int>> carets;
};

struct BindResult {
    bool ok = true;                  // false 表示检查时流程的结构变了，调用者要退回
    int checked = 0;                 // 有几条语句从原文变成了正式语句，页面上这些行会重新排版
    std::vector<std::string> notes;  // 有几个同名的东西时，说明现在指的是哪一个。UTF-8
};

// 以完全相同的方式检查语句，通过的变成正式语句，以后编译时不会再检查，也就不会弹框；不通过的保持原文。
// 要放在 guard::Run、已经开始的撤销事务和 ExactNames 里。
BindResult BindNames(const BindRequest& request);

// 按完全相同的写法找“对象.方法 ()”时，IDE 只看对象自己的类有哪些子程序，说找不到继承来的方法；按拼音或首拼找时才看基类。
// 所以检查语句时，让每个类的子程序编号表里临时加上它继承的公开方法。要放在 guard::Run 里，期间工程里的类和子程序不能增减。
class InheritedMethods {
public:
    InheritedMethods();

    // 执行 work 期间生效。
    template <class Work>
    void During(Work work) {
        Swap();
        guard::Finally(std::move(work), [this] { Swap(); });
    }

private:
    struct List {
        void* buffer;                    // 类里的编号表
        std::vector<std::uint32_t> ids;  // 加上继承的以后
        char* data;                      // 没有换上去时指向 ids，换上去以后是原来的
        std::uint32_t length;
    };
    void Swap();

    std::vector<List> lists_;
};

}  // namespace project

// 改名用到的纯文字处理，不接触 IDE，可以在任意线程使用。文本都是 GBK。
namespace names {

// 代码里的一个名称，不包括文本和注释里的。
struct Token {
    std::size_t begin;
    std::size_t end;
    char before;  // 前面紧挨着的 '.'、'&' 或 '#'，都不是时为 0
    char after;   // 后面紧挨着的 '(' 或 '.'，都不是时为 0
};
// 一行里的全部名称。写法和 IDE 的解析器一致，全角标点也认。
std::vector<Token> Tokens(std::string_view line);

// 语句的文字里，注释前面的单引号在哪里，不算文本里的。没有注释时是全长。
std::size_t RemarkBegin(std::string_view text);

// 英文字母转成小写。IDE 比较名称时不区分大小写。
std::string Fold(std::string_view text);

using Pairs = std::map<std::string, std::string>;  // 转成小写的旧名称 → 新名称

// 确认 after 和 before 只差在一些名称从旧的变成了新的，返回变了几处；有别的不同时返回空。
std::optional<int> CountRenamed(std::string_view before, std::string_view after, const Pairs& pairs);

// 改子程序里的语句：calls 是子程序名，variables 是参数和局部变量名。声明行、文本、注释、成员和别的对象的方法不动。
// touched 不为空时，得到变量名被改过的行号，从 0 数起。
std::string ReplaceInCode(std::string_view text, const Pairs& calls, const Pairs& variables,
                          std::vector<int>* touched = nullptr);

// 一行里的文本、注释或备注里有没有提到 name。英文名称要前后断开才算；只有一个字的名称不查。
bool Mentions(std::string_view line, const std::string& name);
// 是不是“.子程序”声明行。
bool IsSubLine(std::string_view line);

// 对照两组名称，找出哪些是改名：没变的名称当作界线，两条界线之间减少和增加的个数相同，就按顺序一一对应。
std::vector<std::pair<std::string, std::string>> PairNames(const std::vector<std::string>& before,
                                                           const std::vector<std::string>& after);

}  // namespace names
