#pragma once

#include <windows.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ide/project.h"

// 备份文件夹里的文件，以及出了严重错误以后怎样用它们找回没存盘的改动。
//
// 出错以后不再读 IDE 的内存：IDE 自己的读取函数也会改数据，数据损坏时一读，用户随后“另存为”得到的内容就更不完整；
// 万一它在里面转圈，也没有办法停下来。所以恢复文件都在每次修改工程之前就写好，修改成功以后马上补上这一次的。
//
// 一组恢复文件是一份完整的工程副本（.e，能直接打开），加上一个文件夹，放着在它之后变过的代码页和一份“说明.txt”。
// 写一份副本要占用主线程几十到几百毫秒，所以隔一段时间才换新的；代码页只写变过的，几乎不花时间。
// 有密码的工程只有加密的副本，绝不把没加密的内容写到磁盘上，页名也不写。
//
// 这里只管文件，不接触 IDE。
namespace recovery {

// ---------------------------------------------------------------- 备份文件夹
//
// 名称都是“时间 工程名”加上各自的结尾，同一组的前半截完全相同：
//   时间 工程名.e                 打开工程以后，第一次修改之前的备份
//   时间 工程名（恢复用）.e       之后隔一段时间换一份的副本
//   时间 工程名（保存前）.e       保存工程时被覆盖的旧文件
//   时间 工程名（改过的代码）     文件夹，在同一组的 .e 之后的改动
//   时间 工程名（出错说明）.txt   出过严重错误，已经告诉用户用这一组来恢复
// 用户可能直接拿备份接着用，所以起名时先从工程名里去掉以前加的这些，结尾就一定是这一次加的。
enum class Kind { kFirst, kRecovery, kBeforeSave };

// 占住一个文件或文件夹：在这期间别的易语言删不掉它，也不能给它改名，读取和复制不受影响。进程退出时系统会自动放开。
class Hold {
public:
    Hold() = default;
    explicit Hold(const std::filesystem::path& path);  // 占不住时是空的
    Hold(Hold&& other) noexcept : handle_(std::exchange(other.handle_, nullptr)) {}
    Hold& operator=(Hold other) noexcept {
        std::swap(handle_, other.handle_);
        return *this;
    }
    ~Hold();
    explicit operator bool() const { return handle_ != nullptr; }

private:
    HANDLE handle_ = nullptr;
};

struct Backup {
    std::filesystem::path path;  // 没有写成时为空
    Hold hold;
};

// 往备份文件夹里新写一个 .e：先写成只有自己会用的临时文件，写完整了再改成正式的名称。
class Draft {
public:
    explicit Draft(const std::filesystem::path& folder);  // 文件夹不存在时创建
    ~Draft();                                             // 没有提交的话就删掉
    Draft(const Draft&) = delete;
    Draft& operator=(const Draft&) = delete;

    const std::filesystem::path& path() const { return path_; }
    // 新建临时文件，依次写入这两段。全部写进去了才返回 true。
    bool Write(std::string_view first, std::string_view second);
    // 临时文件已经写好、核对过了：换成正式的名称并占住它，再清理旧的。project 是工程的文件名，不含扩展名。
    Backup Commit(Kind kind, const std::wstring& project);
    // 上面两个函数失败的原因，例如“磁盘满了”。
    const std::string& problem() const { return problem_; }

private:
    const std::filesystem::path folder_;
    const std::filesystem::path path_;
    std::string problem_;
};

// 去掉以前加的时间和结尾，太长时截短。
std::wstring PlainName(std::wstring project);
// 每一种备份各留最近几份，一组一起删。正被占住的、用户在里面接着工作过的和别的文件都不动。
void Prune(const std::filesystem::path& folder);
// 写好以后又被改过，说明用户直接打开了它、在里面接着工作。
bool EditedByUser(const std::filesystem::path& file);

// ---------------------------------------------------------------- 恢复文件
//
// 整个进程只有一组。CrashAdvice 和 Warning 可以在任意线程调用，其余只在持有写入锁时调用。
// 出过严重错误以后，这些文件不再变动。

// 工程里的一页。
struct Page {
    std::uint64_t key;  // 改名以后不变
    std::string name;   // UTF-8
    std::string note;   // 重新新建时要知道的，例如“类”，可以为空
    bool has_text;      // 窗口没有文字，只记名称
    std::string text;   // UTF-8
};

struct Copy {
    Kind kind;  // kFirst 或 kRecovery
    Backup file;
    std::uint32_t project;           // 哪一次打开的工程，见 project::Identity
    bool encrypted;                  // 工程有密码
    std::chrono::milliseconds cost;  // 写这一份占用了主线程多久
    std::string time;                // 它是什么时候的样子，见 TimeNow
    project::SaveMark saving;        // 写副本的那一刻的
};

// 本地时间，例如“2026-12-24 12:30:05”。按文字比较就是按先后比较。
std::string TimeNow();

// 刚写好一份完整的副本，从它重新开始，删掉同一次打开的上一份。pages 是写副本的那一刻有哪些页，不看文字。
void Start(Copy copy, const std::vector<Page>& pages);
// 副本里各页的文字，以后和它们相同的就不用写成文件。没有调用过时，每一页都会写。
void SetCopied(const std::vector<Page>& pages);

enum class When { kWriting, kBeforeCompile };
// 该不该先换一份新的副本。changed 表示工程在上次 Start 或 Keep 以后又变过。
// 平时隔一段时间才换；编译之前只要变过就换。
bool Due(std::uint32_t project, bool encrypted, bool changed, When when = When::kWriting);
// 新的副本没有写成，过一段时间再试。reason 是原因。
void Postpone(const std::string& reason);

// 工程变过了。beyond_text 是代码文字里看不出来的改动，写成要做的事，例如“改窗口“登录””，没有就给空串：
// 换新的副本之前它找不回来，要告诉用户重做。
void Changed(const std::string& beyond_text);
// 看看用户有没有存过盘：存过的话，出错以后要先用原来的工程文件，只补存盘以后的改动。原来的文件变了，now 里又看不出存过盘，
// 就说不准是谁改的，到时候让用户自己选。
// 每次写入前后和编译之前都要调用。调用 Changed 和 Keep 之前也要，而且要在读完那些页以后：以前记下的改动都算在存盘以前。
void CheckSaved(std::uint32_t project, const project::SaveMark& now);
// 记下这些页现在的样子，把和副本不同的写成文件。all 表示 pages 是全部的页，其他的已经删掉了。
// 没有全部记下就返回 false，不抛异常。只给了一页而需要全部的页时也返回 false。
bool Keep(const std::vector<Page>& pages, bool all);
// 改动没能记下来，reason 是原因。多半是易语言正忙，也可能是读取工程时出了严重错误。
void Missed(const std::string& reason);
// 工程刚刚由 save_project 存过盘。
void ProjectSaved();

// 上一次修改没能留进恢复文件时，要告诉用户的话；都留好了就返回空。
std::string Warning();

// 出过严重错误以后告诉用户怎么办，以及恢复文件在哪里。没有出过错时返回空。
// 内容在第一次调用时定下来：以后文件再变，可能是用户拿损坏的内容存过盘。
std::string CrashAdvice();
// 上面用到的两步。project 是出错时打开的那一次工程。
std::string Advice(std::uint32_t project);       // 按现在的文件写出这段话
std::string ReportCrash(std::uint32_t project);  // 第一次调用时定下来，存一份在恢复文件旁边，说明.txt 也跟着定下来

}  // namespace recovery
