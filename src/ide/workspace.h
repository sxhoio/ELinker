#pragma once

#include <windows.h>

#include <filesystem>
#include <functional>
#include <list>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "ide/form_writer.h"
#include "ide/project.h"
#include "ide/record_store.h"
#include "ide/records.h"
#include "ide/recovery.h"
#include "ide/rename.h"
#include "line_diff.h"
#include "main_thread.h"

namespace project {
struct FormServices;
}

// 面向工具的读写接口：按名称找页、搜索、替换、整页写入、快照、写入前的工程备份。
//
// 怎么用
//   1. 在工作线程调用一次 project::Enable()，返回空才算启用；没启用时下面的函数都抛 kDisabled。
//   2. 在主线程的 MainThread 建好之后构造一个 Workspace，整个进程共用。析构前要先让所有调用返回。
//   3. 所有成员函数都在工作线程调用，绝不能在 IDE 主线程调用，否则会死锁。可以几个线程同时调用；写入自动排队。
//      它们自己把需要的部分派到主线程，每次只做一页，让 IDE 有机会处理别的消息。
//   4. 改代码：ReadItem 得到一个声明和它的 hash → ReplaceItem 或 EditItem 带上这个 hash。
//      只核对这个声明，同一页别处被用户改过不算冲突，也不会丢。EditPage 按内容查找替换，不用 hash。
//      WritePage 和 RestorePage 覆盖整页，所以核对整页的 hash。
//   5. 改名用 Rename，所有用到的地方一起变。ReplaceItem 和 EditItem 的内容里声明的名称变了，也当作改名处理。
//   每次写入都先读最新的内容，在它上面改。读和写之间内容又变了，就在新内容上重新核对、重新计算，最多再试 3 次。
//
// 文本都是 UTF-8、以 \n 分行，不含 IDE 复制时加的“.版本”和“.支持库”行；行号从 1 数起。
//
// 可能抛出的错误，what() 都是给 AI 看的中文（UTF-8）
//   Workspace::Conflict         hash 对不上，页面没有改动。latest 是最新的内容。
//   Workspace::Problem          参数不对或做不到，页面没有改动。照说明改参数，不要原样重试。
//   project::Error              reason 见 project.h：
//       kBusy                   开着对话框、菜单、预览，正在打开工程或编译，或者用户正在编辑要改的地方。稍后重试。
//       kReadOnly               工程只读或正在调试，要用户处理。
//       kNoProject kNotFound kNoText kUnsupported   没有工程；页被删了；窗口设计页没有文本；不是普通源程序等。
//       kFailed kDisabled       IDE 执行失败；停用。写入时遇到 kFailed 且说“没能恢复”，要让用户检查这一页。
//   MainThreadBusy、MainThreadStopped   原样来自 MainThread，工作没有执行。
//
// 写入的保证
//   - 除了上面说的“没能恢复”，只要抛了错误，页面就和写入前完全一样。
//   - 成功表示重读过，和要求的内容一致，只允许 IDE 重新排版：缩进、分隔用的空行、声明行末尾的逗号，
//     以及 IDE 认得的语句里的空格、标点和补上的括号。以返回的 hash 为准。
//   - 名称按完全相同的写法找，写完以后编译不会再弹框问是哪一个；同名的有几个时在 notes 里说明。
//   - 只替换有变化的子程序，整个写入是一步撤销，不切换用户的界面。没有变化时不写，也不产生快照。
//   - 程序集/类的名称不能在这里改（走 rename_item 或 edit_code_item）；基类、公开（仅类）和备注可以改。支持库、常量、图片、声音不能改，会抛 Problem。
//   - 每次打开工程后的第一次写入之前先备份工程，大工程约占用主线程 0.3 秒。备份不成功就不写。
//     以后每次写入前后，把变过的代码页写进恢复文件夹，隔一段时间换一份完整的副本，见 recovery.h。
//     工程有密码时，备份由 IDE 自己的存盘函数写出，带同样的密码，在主线程上写磁盘。
class Workspace {
public:
    struct Problem : std::runtime_error {
        using std::runtime_error::runtime_error;
    };

    // ide_window 是 IDE 主窗口，开着模态框时它会被禁用。备份写到 backup_folder，不存在时创建。
    Workspace(MainThread& main_thread, HWND ide_window, std::filesystem::path backup_folder)
        : main_thread_(main_thread), ide_window_(ide_window), backup_folder_(std::move(backup_folder)) {}
    // 构造时给的那个，工具要直接派工作到主线程时用。
    MainThread& main_thread() const { return main_thread_; }

    struct PageInfo {
        std::string name;  // 固定表是“全局变量”“数据类型”“DLL命令”“常量”“图片”“声音”
        project::PageType type;
        bool is_class;
        int rows;          // IDE 编辑器里的行数，和文本行数不同。窗口设计页没有，为 0
    };
    struct PageList {
        std::string project_path;  // 没存过盘时为空
        std::vector<PageInfo> pages;
    };
    // filter 是名称通配符，空串表示全部。
    PageList ListPages(const std::string& filter);

    struct SearchOptions {
        std::vector<std::string> patterns;
        std::string page;  // 名称通配符，空串表示全部
        bool case_insensitive = false;
        int context = 0;
        int offset = 0;
        int limit = 100;
        bool regex = false;  // patterns 是正则表达式，按行匹配
    };
    struct Match {
        std::string page;
        int line;
        std::string sub;  // 所在的子程序，不在子程序里时为空
        std::vector<int> patterns;         // 命中了哪几个文本，从 0 数起
        int first_line;                    // lines 里第一行的行号，没有上下文时等于 line
        std::vector<std::string> lines;
        // 长文本常量的正文命中时才有。
        struct LongText {
            std::string constant;
            int line;          // 第一个命中行是正文的第几行
            std::string text;  // 它的内容，很长时只有命中处附近
            int matched_lines;
        };
        std::optional<LongText> long_text;
    };
    struct SearchResult {
        std::vector<Match> matches;
        int total;  // 命中的行数，不受 offset 和 limit 影响
    };
    SearchResult Search(const SearchOptions& options);

    struct PageText {
        std::string name;
        std::string text;
        std::string hash;  // 整页的 SHA-256；ReadItem 返回的是这个声明的
        int total_lines;   // 整页的行数
        int start_line;    // text 从整页的哪一行开始
    };
    struct Conflict : Problem {
        Conflict(const std::string& message, PageText latest, bool is_item)
            : Problem(message), latest(std::move(latest)), is_item(is_item) {}
        const PageText latest;  // 最新的内容。整页太长时只有开头
        const bool is_item;     // latest 是一个声明，不是整页
    };
    PageText ReadPage(const std::string& page, int start_line, int line_count);
    // 一个完整的声明，例如一个子程序。有重名而没有指定第几个时，抛 Problem 并列出它们的行号。
    PageText ReadItem(const std::string& page, const std::string& name, std::optional<int> occurrence);

    struct Edit {
        std::string old_text;
        std::string new_text;
        bool replace_all = false;
    };
    using Hunk = line_diff::Hunk;
    struct Renamed {
        struct Page {
            std::string name;
            int count;  // 改了几处，包括声明自己
        };
        struct Mention {
            std::string page;
            int line;
            std::string text;
        };
        std::string page;                // 改名后声明所在的页，改程序集的名称时和原来的不同
        std::string item_hash;           // 改名后这个声明的 SHA-256
        std::vector<Page> pages;
        std::vector<Mention> mentions;   // 文本、注释和备注里还有旧名称的行，没有改，只给开头几处
        int mentions_total = 0;
        std::vector<std::string> unclear;  // 本来就有错、看不出指向谁的语句，没有改
        std::vector<std::string> notes;    // 改名带来的影响，例如事件不再触发
        std::string backup;
    };
    struct WriteResult {
        std::string hash;         // 写入后整页的 SHA-256；dry_run 时是预计的内容
        std::string item_hash;    // 只有 ReplaceItem 和 EditItem 有：写入后这个声明的 SHA-256，它被删掉时为空
        std::vector<Hunk> hunks;  // 和写入前相比的差异。ReplaceItem 和 EditItem 的行号从声明的第一行数起
        std::string snapshot_id;  // 用它可以恢复到写入前；没有改动或 dry_run 时为空
        std::string backup;       // 这次写入前新做的工程备份的路径，没有新做时为空
        std::optional<Renamed> renamed;  // 声明的名称变了，同时更新了别处的引用。这时没有 snapshot_id
        std::vector<std::string> notes;  // 新写的代码用到的名称不止一个时，说明现在指的是哪一个
    };
    // 一个声明，以及调用者以为它现在的内容。
    struct ItemRef {
        std::string page;
        std::string name;
        std::optional<int> occurrence;
        std::string hash;
    };
    // 把声明的第 start 到 end 行换成 text，行号从声明的第一行数起。end 是 start - 1 时表示插在第 start 行前面。
    struct LineEdit {
        int start;
        int end;
        std::string text;  // 末尾的一个换行可有可无；空串表示删除
    };
    WriteResult ReplaceItem(const ItemRef& item, const std::string& text, bool dry_run);
    // 行号都以修改前为准，各组不能重叠。
    WriteResult EditItem(const ItemRef& item, const std::vector<LineEdit>& edits, bool dry_run);
    WriteResult EditPage(const std::string& page, const std::vector<Edit>& edits, bool dry_run);
    WriteResult WritePage(const std::string& page, const std::string& base_hash, const std::string& text, bool dry_run);
    // snapshot_id 为空时恢复到最近一次写入之前。恢复本身也是一次写入，可以再恢复回来。
    WriteResult RestorePage(const std::string& page, const std::string& base_hash, const std::string& snapshot_id);
    // 要改名的声明。member 不为空时，改它的参数、局部变量或成员。hash 不为空时先核对，和 ReadItem 返回的一样。
    struct NameRef {
        std::string page;
        std::string name;
        std::string member;
        std::string hash;
    };
    // 改名，所有用到的地方一起变，是一步撤销。不能全部更新、重名、不合法或会改变别处的含义时抛错误，工程没有改动。
    Renamed Rename(const NameRef& what, const std::string& new_name, bool dry_run);
    // 新建程序集或类；结果里只有 hash、backup 和 notes。
    WriteResult AddPage(bool is_class, const std::string& name, const std::string& text);
    // 删除普通程序集或类；base_hash 是整页的 hash。结果里只有 backup。
    WriteResult DeletePage(const std::string& page, const std::string& base_hash);

    // 别的模块要改工程时（例如导入模块）走这里：和上面的写入排队，检查能不能写、没备份过就先备份，再调用 work。
    // work 在调用线程执行，返回工程有没有改动。what 是这次要做的事，例如“添加易模块“甲””，出错以后用来告诉用户要重做什么。
    // 返回这次新做的工程备份的路径，没有新做时为空。
    std::string Modify(const std::string& what, const std::function<bool()>& work);
    // 编译之前调用：编译也会出严重错误，工程有没存盘的改动时，先保证磁盘上有一份跟得上的完整副本。不抛异常，
    // 没留成时照样可以编译，原因见 recovery::Warning。
    void BeforeCompile();

    struct SaveResult {
        std::string path;
        unsigned long long size = 0;
        std::string mtime;         // 带时区的 ISO 8601
        bool had_changes = false;  // 保存前有没有没保存的修改
        std::string backup;        // 被覆盖的旧文件的备份，本来没有这个文件时为空
        std::string note;          // IDE 有提醒时才有
    };
    // 把工程保存到它自己的文件，和用户按 Ctrl+S 一样，绝不弹出对话框。expected_path 不为空时先核对工程路径。
    // 每次都先备份磁盘上的旧文件。抛异常时没有保存，旧文件保持原样；还原不了时会说明备份在哪里。
    SaveResult Save(const std::string& expected_path);

    // 常量、图片和声音，见 records.h。改动各是一步撤销，不打开页，不切换界面。
    // 名称不区分英文大小写。没有名称的常量行和模块带来的常量不会列出，也不会被改动。
    // hash 对不上，或者改已有的却没有带 hash 时，抛 Conflict，里面是现在的内容和 hash。
    //
    // filter 是名称通配符，空串表示全部。full 为 false 时，文本只给开头 100 个字。
    std::vector<records::Constant> ReadConstants(const std::string& filter, bool full);
    // 全部成功，或者全部不改。名称不能和图片、声音、模块或支持库的常量相同。
    // 改名后，IDE 检查过的代码会自动用新名称；刚用工具写入、还没编译过的代码不会，要自己改。
    // 单独的 \n 会存成 \r\n，原来就只用 \n 换行的除外。
    records::ConstantsWritten WriteConstants(const std::vector<records::ConstantEdit>& edits);
    // type 为空表示图片和声音都要。
    std::vector<records::Resource> ListResources(std::optional<project::PageType> type);
    // 加入任意文件，单个最大 64 MB，图片、声音和常量合计最大 128 MB。同名的已经存在时替换它的内容，代码里的引用不受影响。
    records::ResourceWritten AddResource(const records::ResourceFile& file);
    // 原样写成新文件，path 要是完整路径。已有同名文件时抛 Problem，不覆盖。
    records::Resource ExportResource(project::PageType type, const std::string& name, const std::filesystem::path& path);
    // 返回这次新做的工程备份的路径，没有新做时为空。
    std::string DeleteResource(project::PageType type, const std::string& name, const std::string& hash);

    // 窗口界面，用法、错误和保证见 form_writer.h。
    //
    // 组件的位置、层级和事件总是全部给出。组件自己的属性读起来慢，所以只读 choose 挑出的组件（按编号），一个都
    // 没挑就不读。choose 看到的就是返回的这份窗口数据，只是还没有属性；它在调用线程上执行，抛出的异常原样传出。
    forms::View ReadForm(const std::string& form,
                         const std::function<std::vector<std::uint32_t>(const forms::View&)>& choose);
    forms::Written EditForm(const std::string& form, const std::string& hash, const std::vector<forms::Edit>& edits, bool dry_run);
    forms::Written AddForm(const forms::NewForm& form);
    // 和在 IDE 里删除一样，窗口程序集保留下来，变成普通程序集。
    forms::Written DeleteForm(const std::string& form, const std::string& hash);
    std::vector<forms::Event> ListFormEvents(std::uint32_t type);
    std::string HotKeyText(std::uint32_t hot_key);

private:
    struct Target {
        project::PageId id;
        std::string name;
        bool is_class;
    };
    class Writing;
    struct Snapshot {
        std::string id;
        project::PageId page;
        std::string text;  // GBK 原文
    };
    std::vector<Target> FindPages(const std::string& pattern);
    Target FindPage(const std::string& name);
    std::string ReadRaw(const Target& page);
    // 常量页的文字返回给调用者之前经过这里，见 record_format::ShowTextLengths。别的页不动。
    // constants 不为空时得到全部常量记录，这时读不到就抛异常。
    std::map<int, std::size_t> ShowTextLengths(const Target& page, std::string& text,
                                               std::vector<project::Record>* constants = nullptr);
    PageText ShownPart(const Target& target, const std::string& page, const std::string& text, int start_line, int line_count);
    void CheckPageHash(const Target& target, const std::string& page, const std::string& text, const std::string& base_hash);
    void RequireIdle() const;
    // 由 change(页, 最新的整页内容) 核对并得出新内容，再写入。change 可能调用几次。
    // written 不为空时，得到写入后的整页内容；dry_run 时是预计的内容。
    // 换掉一个声明时，它的名称或成员的名称变了。
    struct ItemEdit {
        int first_line = 0;  // 声明在原来那一页的行，含首尾
        int last_line = 0;
        std::string text;    // 新的内容
        std::vector<project::NameChange> changes;
    };
    WriteResult Write(const std::string& page, bool dry_run,
                      FunctionRef<std::string(const Target&, const std::string&)> change, std::string* written = nullptr,
                      const ItemEdit* item = nullptr);
    WriteResult WriteItem(const ItemRef& item, bool dry_run, FunctionRef<std::string(const std::string&)> change);
    // 以下几个在 workspace_rename.cpp。
    // 找出一个声明改了哪些名称。只有它自己用的（参数和局部变量）直接在 edit.text 里改好，其余的放进 edit.changes。
    void FindRenames(const Target& page, const std::string& page_text, ItemEdit& edit);
    struct PreparedRename;
    PreparedRename PrepareRename(Writing& writing, std::vector<project::NameChange> changes, bool dry_run, bool keep_dll_entry);
    Renamed Summarize(Writing& writing, const PreparedRename& prepared, const project::RenameOutcome& outcome,
                      const Target& page);
    // 改名，再写入声明的其他改动，合成一步撤销。读完以后工程又变了就返回 false，没有改动。
    bool WriteRenamed(Writing& writing, const Target& page, const std::string& old_raw, const ItemEdit& edit, bool dry_run,
                      WriteResult& result, std::string& written);
    // 以下几个在 workspace_forms.cpp。
    Target FindForm(const std::string& name);
    void Remember(forms::Version version);
    // hash 对不上，而且 used 里的组件变了时抛 Conflict。used 为空指针时整个窗口都不能变。
    void CheckFormConflict(const std::string& hash, const forms::Version& latest, const project::FormData& data,
                           const std::set<std::uint32_t>* used);
    project::FormServices FormServicesOf();
    void CheckSession();
    // 一次写入，从排队到结束。所有写入都用它：要先有它才能调用 Backup，写成功离开时由它把改动补进恢复文件，所以不会漏。
    class Writing {
    public:
        // beyond_text 是代码文字里看不出来的改动，写成要做的事，例如“改窗口“登录””，没有就给空串。
        Writing(Workspace& workspace, std::string beyond_text);
        ~Writing();
        Writing(const Writing&) = delete;
        Writing& operator=(const Writing&) = delete;
        // 每次修改之前都要调用，保证磁盘上有能找回全部改动的文件，见 recovery.h。
        // 打开工程后第一次调用时做一份完整的备份并返回它的路径，以后返回空。失败时抛异常，不能写入。
        std::string Backup();
        // 在主线程执行这次修改，返回 work 的结果。
        template <class Work>
        auto Call(Work work) {
            return workspace_.main_thread_.Call([&] {
                before_ = project::GetChangeMark();
                auto result = work();
                after_ = project::GetChangeMark();
                saving_ = project::GetSaveMark();
                return result;
            });
        }
        // 这次修改只会动到这些页的文字，离开时就不用把别的页都读一遍。没有调用过时当作每一页都可能变。
        struct Touched {
            project::PageId id;
            std::string name;
            std::string text = {};  // UTF-8，空的到时候再读
            std::string note = {};  // 见 recovery::Page
        };
        void Only(std::vector<Touched> pages) { only_ = std::move(pages); }
        // 其实没有改动，离开时不用补。
        void Unchanged() { started_ = false; }

    private:
        bool KeepOnly();

        Workspace& workspace_;
        const std::lock_guard<std::mutex> lock_;
        const std::string beyond_text_;
        const int exceptions_;
        bool started_ = false;
        std::optional<project::ChangeMark> before_, after_;  // 最近一次修改前后的状态
        project::SaveMark saving_;                           // 最近一次修改以后的
        std::optional<std::vector<Touched>> only_;
    };
    // 让恢复文件跟上工程现在的样子。
    void UpdateRecovery(const std::string& beyond_text);
    project::Identity CopyProject(recovery::Kind kind, std::filesystem::path& path);
    std::vector<recovery::Page> ReadTextPages();
    std::string ReadTextPage(project::PageId id);
    recovery::Backup BackUpOldFile(const std::filesystem::path& file);  // 在 workspace_save.cpp
    template <class Plan>
    std::string ChangeRecords(project::PageType type, const std::string& beyond_text, Plan plan);

    MainThread& main_thread_;
    const HWND ide_window_;
    const std::filesystem::path backup_folder_;

    std::mutex write_mutex_;  // 一次只做一个写入，由 Writing 锁住；以下成员只在持有它时使用
    std::optional<project::Identity> session_;  // 已经备份过的那次打开
    std::list<Snapshot> snapshots_;             // 旧的在前
    int next_snapshot_ = 1;

    std::mutex forms_mutex_;
    std::list<forms::Version> form_versions_;  // 最近读过的窗口，旧的在前
};
