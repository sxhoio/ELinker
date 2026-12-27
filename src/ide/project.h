#pragma once

#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

// 直接访问 IDE 内存里的工程：页列表、页文本、工程状态、内存备份。修改页见 page_writer.h。
//
// 这里的函数全程只读：不打开页、不切换界面、不碰剪贴板和撤销记录。
// 除 Enable 和 Image 外，都只能在 IDE 主线程调用；出错一律抛 Error。
// 返回的名称、路径和代码都是 IDE 里的原始 GBK 字节，离开主线程后用 GbkToUtf8 转换。
namespace project {

struct Error : std::runtime_error {
    enum class Reason {
        kDisabled,     // 没有通过核对，或者之前发生过内存错误，整体停用
        kBusy,         // IDE 现在不能访问，稍后可以重试
        kNoProject,    // 没有打开工程
        kNotFound,     // 没有这一页，可能已被删除
        kNoText,       // 这种页没有代码文本
        kUnsupported,  // 这种工程或这种内容不支持
        kReadOnly,     // 工程只读或正在调试，不能修改
        kChanged,      // 页的内容和调用者以为的不同，没有做任何改动
        kFailed,       // IDE 执行失败
    };
    Error(Reason reason, const std::string& message, bool brief = false)
        : std::runtime_error(message), reason(reason), brief(brief) {}
    const Reason reason;
    // 只会是 kBusy：请求从别的消息循环进来，又看不出是对话框、菜单这些要等用户的情况，多半一会儿就好。
    // 同一个任务里第一次访问工程就会抛出，所以什么都没做，可以整个重来。MainThread 会自己再试。
    const bool brief;
};

// 核对用到的每个内部入口，全部一致才启用。返回空表示已启用，否则是停用的原因，可以直接给用户看。
// 只在第一次核对，以后直接返回：我们自己挂钩以后，入口的字节就变了。
// 停用时要读磁盘和计算哈希，不要在主线程调用。
const std::string& Enable();

// 每次在主线程开始一批工作时调用，记下这次是不是由 IDE 最外层的主循环派发的。不是就说明调用栈下面还压着
// 一个没做完的操作，例如正在打开工程、编译、显示菜单，工程的数据可能只建好了一半，此时所有访问都抛 kBusy。
// IDE 的“有工程”标志在打开过程中就已经是 1，不能用来判断。
// frame 是窗口过程的栈帧，也就是保存的 EBP 所在的位置。
void NoteCallStack(void* const* frame);

// 出过严重错误（例如访问违规）以后，IDE 的内存可能已经损坏，对工程的访问一律抛 kDisabled，连读取也不行，
// 原因和恢复的办法见 recovery.h。返回出错时打开的是哪一次的工程，没有出过错时为空。可以在任意线程调用。
struct Identity;
std::optional<Identity> CrashedIn();

// 数值和官方 FN_GET_ACTIVE_WND_TYPE 的返回值相同。
enum class PageType : std::uint32_t {
    kCode = 1,  // 程序集或类
    kDataType = 2,
    kGlobalVar = 3,
    kDllCommand = 4,
    kForm = 5,  // 窗口设计页，没有文本
    kConstant = 6,
    kPicture = 7,
    kSound = 8,
};

// 固定的六张表的名称（UTF-8），例如“全局变量”。程序集和窗口返回空串。
const char* FixedPageName(PageType type);

// 页的标识。object 是程序集或窗口在工程里的编号，改名和移动都不变；其他类型各只有一页，固定为 0。
struct PageId {
    PageType type;
    std::uint32_t object;
    bool operator==(const PageId&) const = default;
};

struct Page {
    PageId id;
    std::string name;    // 只有程序集、类和窗口有名称，其他类型为空
    bool is_class;       // 是类，不是普通程序集
    std::uint32_t peer;  // 窗口程序集对应的窗口编号，或者窗口对应的程序集编号；没有则为 0
};

// 列出所有页：先是程序集和类，再是窗口，都按工程里的先后；最后是六个固定的页。隐藏的程序集不列出。
std::vector<Page> ListPages();

// 一页的完整文本，行以 \r\n 分隔，和在 IDE 里全选复制的内容一致，
// 但不含复制时加在最前面的“.版本”和“.支持库”行。空页返回空串。
// 唯一的不同：屏蔽的“判断开始”写成“.' 判断开始”，不是 IDE 的“.判断开始断”。
std::string ReadPage(PageId id);

// 一页在 IDE 编辑器里占几行。不生成文本，比 ReadPage 快一个数量级。编辑器的行和文本的行不是一一对应的
// （表头、空行、流程结束语句算法都不同），只能用来比较页的大小。
int CountRows(PageId id);

struct State {
    std::string path;  // 源文件完整路径，还没存过盘时为空
    bool modified;
    bool debugging;    // 正在调试运行，或停在断点
    bool read_only;
};

// 当前工程的状态。没有工程或 IDE 正忙时抛 Error，所以也用来判断现在能不能访问。
State GetState();

// 现在能不能修改工程：在 GetState 的基础上，只读和调试时也抛 Error。
// 能修改时，顺便清掉属性表里已经失效的设计器指针，后面刷新页面才安全。所以每次修改和编译都要先调用它，
// 而且要放在同一次主线程调用里，中间不能处理消息。
void CheckWritable();
// 只做上面说的清理，编译后要运行时用。先要确认现在能访问工程。
void DropStaleDesigner();

// 用来判断是不是还在同一次打开的工程里。IDE 不通知工程的打开和关闭，所以在工程的标志里放一个我们自己的编号：
// 新建、打开和关闭工程时 IDE 把标志整个清零，编辑、撤销、保存、另存和编译都不动它。第一次取的时候才放进去。
// 不能看撤销位置：用户撤销、撤销记录满了丢掉开头、“重新关联程序名称”，都会让它变小。
struct Identity {
    std::uint32_t number;
    bool operator==(const Identity&) const = default;
};
Identity GetIdentity();

// 两次取到的相同，就说明中间没有人改过工程，用来省掉重复的读取。IDE 没有修改计数，所以看撤销记录：位置和最近的内容。
// 不进撤销记录的改动（例如增减支持库）只在第一次时看得出来。取的时候只读固定的几处，不检查现在能不能访问，
// 出过严重错误时除外。
struct ChangeMark {
    std::uint32_t position;
    std::uint32_t recent;  // 最近一段撤销记录的哈希
    bool forced;           // 有过不能撤销的改动
    bool encrypted;        // 工程有密码
    bool operator==(const ChangeMark&) const = default;
};
ChangeMark GetChangeMark();

// 看得出存没存过盘的几样。同一次打开里，path 或 position 变了，或者 forced 从有变成没有，中间就一定存过盘；都没变时说不准：
// 撤销回上次存盘的位置再存一次，这里看不出来。
struct SaveMark {
    std::string path;            // 源文件完整路径，还没存过盘时为空
    std::uint32_t position = 0;  // 上次存盘时的撤销位置
    bool forced = false;         // IDE 的“强制视为已修改”，存盘时清掉
};
// 只读固定的几处，不检查现在能不能访问，出过严重错误时除外。
SaveMark GetSaveMark();
// 出严重错误的那一刻记下的。没有出过错时为空。可以在任意线程调用。
std::optional<SaveMark> SaveMarkAtCrash();

// 工程在内存里的完整映像，包含没保存的改动。bytes 后面接上 tail 就是一个完整的 .e 文件。可以在任意线程使用和销毁。
class Image {
public:
    // 接管 memory。内容不是完整的工程时抛 Error。page 是打开这个文件时显示的程序集，0 表示不指定。
    explicit Image(HGLOBAL memory, std::uint32_t page = 0);
    ~Image();
    Image(Image&& other) noexcept;
    Image(const Image&) = delete;
    Image& operator=(const Image&) = delete;

    std::string_view bytes() const { return bytes_; }
    const std::string& tail() const { return tail_; }

private:
    HGLOBAL memory_;
    std::string_view bytes_;
    std::string tail_;
};

// 导出到内存时，IDE 不写“打开着哪些页”。少了这一段，文件里的内容是全的，但打开以后右边一片空白、标题里也没有工程名，
// 看起来就像打开了一个空白工程。所以在结束段 end 前面补上一段：打开程序集 page。返回补好的这两段。
std::string OpenPageTail(std::string_view end, std::uint32_t page);

// 导出当前工程。不改变工程路径和“已修改”状态，也不写磁盘；写文件由调用者在其他线程做。
// 得到的内容没有加密，所以工程有密码时抛 kUnsupported，要改用 SaveEncrypted。
Image ExportImage();

// 当前工程有没有密码。
bool HasPassword();

// 有密码的工程用这个备份：由 IDE 自己的存盘函数写成文件，带同样的密码加密，包含没保存的改动。
// path 是系统代码页的完整路径。工程的路径、“已修改”状态和界面都不变，中途出错也一样。
// 没写成时返回 false 或者抛 Error，可能留下写了一半的文件（也是加密的），由调用者删除。
bool SaveEncrypted(const std::string& path);

}  // namespace project
