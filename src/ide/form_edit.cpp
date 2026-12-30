#include "ide/form_edit.h"

#include <windows.h>

#include <detours.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <list>
#include <optional>
#include <set>
#include <span>
#include <string_view>
#include <tuple>
#include <utility>

#include "ide/access.h"
#include "ide/code_text.h"
#include "ide/entries.h"
#include "ide/form_access.h"
#include "ide/form_format.h"
#include "ide/form_units.h"
#include "ide/gbk.h"
#include "ide/page_writer.h"
#include "module.h"

namespace project {

using namespace access;
using form_format::Item;
using names::Fold;
using Reason = Error::Reason;

namespace {

// ---------------------------------------------------------------- 内部入口

// 记录集合，布局。
struct Collection {
    void* vtable;
    int count;
    entries::Buffer data;
    void* project;
};
static_assert(sizeof(Collection) == 0x20);
void* const kFormCollectionVtable = reinterpret_cast<void*>(ide_version::Moved(0x5F7A5C));

// 以下几个既改数据又记撤销，不需要设计器。id 为 0 表示窗口自己。
const auto SetItemText = reinterpret_cast<void(__stdcall*)(void* form, std::uint32_t form_id, std::uint32_t id,
                                                           const void* text, int what)>(ide_version::Moved(0x510E10));
const auto SetGeometry = reinterpret_cast<void(__stdcall*)(void* form, std::uint32_t form_id, std::uint32_t id, int value,
                                                           int property)>(ide_version::Moved(0x511520));
const auto SetState = reinterpret_cast<void(__stdcall*)(void* form, std::uint32_t form_id, std::uint32_t id, int property,
                                                        int value)>(ide_version::Moved(0x511280));
const auto SetTabIndex =
    reinterpret_cast<void(__stdcall*)(void* form, std::uint32_t form_id, std::uint32_t id, int value)>(ide_version::Moved(0x511410));
const auto SetCursorData = reinterpret_cast<void(__stdcall*)(void* form, std::uint32_t form_id, std::uint32_t id,
                                                             const void* data, int size)>(ide_version::Moved(0x5110F0));

// 记录集合的操作，不记撤销。
const auto SerializeRecord = reinterpret_cast<int(__thiscall*)(void* records, std::uint32_t id, entries::Buffer*)>(ide_version::Moved(0x4E7060));
const auto SerializeRange =
    reinterpret_cast<int(__thiscall*)(const void* records, int first, int count, entries::Buffer*)>(ide_version::Moved(0x4E6F80));
const auto RemoveRecord = reinterpret_cast<void(__thiscall*)(void* records, std::uint32_t id)>(ide_version::Moved(0x4E6D40));
const auto RemoveRange = reinterpret_cast<void(__thiscall*)(void* records, int first, int last)>(ide_version::Moved(0x4E6D80));
const auto InsertRecords =
    reinterpret_cast<void(__thiscall*)(void* records, int index, const Collection* source, int first, int count)>(ide_version::Moved(0x4E7220));
const auto RemoveBytes =
    reinterpret_cast<void(__thiscall*)(void* records, std::uint32_t id, int offset, int size)>(ide_version::Moved(0x4E6EE0));
const auto InsertBytes =
    reinterpret_cast<void(__thiscall*)(void* records, std::uint32_t id, int offset, const void* data, int size)>(ide_version::Moved(0x4E6F30));

// 设计器。
const auto RebuildDesigner = reinterpret_cast<int(__thiscall*)(void* designer, int reset, int first)>(ide_version::Moved(0x515E50));
const auto SyncGeometry = reinterpret_cast<void(__thiscall*)(void* designer)>(ide_version::Moved(0x5193E0));
const auto RebuildMenu = reinterpret_cast<void(__thiscall*)(void* designer)>(ide_version::Moved(0x51D690));
// 按记录里的先后，把一个活动组件放到正确的上下次序。
const auto RestackUnit = reinterpret_cast<void(__thiscall*)(void* designer, std::uint32_t id)>(ide_version::Moved(0x51D6E0));
// 窗口上菜单条的高度。
const auto GetMenuHeight = reinterpret_cast<int(__thiscall*)(void* designer)>(ide_version::Moved(0x51D630));

// 窗口和事件子程序。
const auto FormsAllowed = reinterpret_cast<int(__thiscall*)(void* project)>(ide_version::Moved(0x467110));
const auto InsertForm = reinterpret_cast<int(__thiscall*)(void* host, void* project, int index)>(ide_version::Moved(0x50EA70));
// 新建事件子程序，没有窗口程序集时先建一个。名义上要一个编辑器对象，实际只读窗口和工程两个字段。
const auto AddEvent = reinterpret_cast<void(__thiscall*)(entries::PageView*, std::uint32_t id, int event)>(ide_version::Moved(0x5107E0));
const auto CloseEditors = reinterpret_cast<void(__thiscall*)(void* host, int type, void* object)>(ide_version::Moved(0x409950));
const auto RecordRemoval =
    reinterpret_cast<void(__thiscall*)(void* host, void* project, PageType type, std::uint32_t id)>(ide_version::Moved(0x50E210));
const auto DeleteFormObject = reinterpret_cast<void(__thiscall*)(void* table, std::uint32_t id, int keep_name)>(ide_version::Moved(0x4E9E60));
// 放弃还没提交的撤销事务，只丢掉记录，不还原数据。
const auto AbandonUndo = reinterpret_cast<void(__thiscall*)(void* undo)>(ide_version::Moved(0x50BF00));
const auto RefreshTitles = reinterpret_cast<void(__thiscall*)(void* host)>(ide_version::Moved(0x46DA10));

constexpr std::uintptr_t kMainFrame = 0x67602C;
constexpr std::size_t kPropertyPane = 0x594;     // 主框架里的属性表窗口对象
constexpr std::size_t kPaneList = 0xF4;           // 属性表：上面的组件列表
constexpr std::size_t kCurrentDesigner = 0x8A8;  // 主框架里，属性表正在显示哪个设计器
constexpr std::size_t kWindowHandle = 0x1C;
constexpr std::size_t kNextControlId = 0x98;     // 设计器：下一个活动组件用的控件编号
constexpr std::size_t kFormSelected = 0x78;      // 设计器：选中了窗口自己
constexpr std::size_t kSelection = 0x7C;         // 设计器：选中的组件编号，缓冲区
constexpr std::size_t kPendingUndo = 0x20;       // 撤销对象里还没提交的记录
const std::size_t kIdCounter = ide_version::ProjectField(0x1F0);        // 工程里已经用掉的编号
constexpr std::size_t kAssemblyForm = 0x40;      // 程序集：对应的窗口
constexpr std::uintptr_t kDefaultFormWidth = 0x6755A4;
constexpr std::uintptr_t kDefaultFormHeight = 0x6755A8;

constexpr std::uint16_t kInsertItem = 403;
constexpr std::uint16_t kRemoveItem = 404;
constexpr std::uint16_t kPasteItems = 410;
constexpr std::uint16_t kReplaceMenus = 414;

constexpr std::size_t kLargestContent = 64 << 20;

struct Signature {
    std::uintptr_t address;
    std::string_view bytes;
    std::string_view mask;  // ? 的位置是绝对地址或跳转距离，不比较
};

// 防止入口被别的插件改过。第一次用到时 Enable 已经核对过，这里防的是后来才改的。
constexpr std::string_view kFrameSetup{"\x64\xA1\x00\x00\x00\x00\x6A\xFF\x68", 9};
constexpr std::string_view kFrameSetup2{"\x6A\xFF\x68\x00\x00\x00\x00\x64", 8};
const Signature kSignatures[] = {
    {0x510E10, kFrameSetup2, "xxx????x"},
    {0x511520, {"\xA1\x5C\x62\x67\x00\x53\x55\x56\x83\xF8\xFF\x57\x0F\x84\x05", 15}, "xxxxxxxxxxxxxxx"},
    {0x511280, {"\xA1\x5C\x62\x67\x00\x53\x55\x56\x83\xF8\xFF\x57\x0F\x84\x6B", 15}, "xxxxxxxxxxxxxxx"},
    {0x511410, {"\xA1\x5C\x62\x67\x00\x53\x55\x56\x83\xF8\xFF\x57\x0F\x84\xF3", 15}, "xxxxxxxxxxxxxxx"},
    {0x5110F0, {"\xA1\x5C\x62\x67\x00\x83\xEC\x08\x83\xF8\xFF\x53", 12}, "xxxxxxxxxxxx"},
    {0x4E7060, kFrameSetup, "xxxxxxxxx"},
    {0x4E6D40, {"\x56\x57\x8B\x7C\x24\x0C\x6A\x00\x6A", 9}, "xxxxxxxxx"},
    {0x4E6D80, {"\x83\xEC\x14\x53\x8B\x5C\x24\x1C\x55\x56\x8B\x71\x04\x57\x3B\xDE", 16}, "xxxxxxxxxxxxxxxx"},
    {0x4E7220, {"\x83\xEC\x08\x53\x55\x56\x57\x8B\x7C\x24\x28\x8B\xE9\x85\xFF", 15}, "xxxxxxxxxxxxxxx"},
    {0x4E6EE0, {"\x56\x8B\xF1\x8B\x46\x18\x85\xC0\x75\x04\x33\xC9\xEB\x03\x8B\x4E\x10", 17}, "xxxxxxxxxxxxxxxxx"},
    {0x4E6F30, {"\x56\x8B\xF1\x8B\x46\x18\x85\xC0\x75\x04\x33\xC9\xEB\x03\x8B\x4E\x10", 17}, "xxxxxxxxxxxxxxxxx"},
    {0x515E50, kFrameSetup2, "xxx????x"},
    {0x5193E0, {"\x83\xEC\x28\x53\x55\x56\x33\xED", 8}, "xxxxxxxx"},
    {0x523C70, kFrameSetup, "xxxxxxxxx"},
    {0x51D6E0, {"\x57\x8B\xF9\x8B\x4C\x24\x08\x8D\x44\x24\x08", 11}, "xxxxxxxxxxx"},
    {0x51D630, {"\x8B\x89\x90\x00\x00\x00\x6A\x00\x6A\x00\x68\x85\x83", 13}, "xxxxxxxxxxxxx"},
    {0x50EA70, kFrameSetup2, "xxx????x"},
    {0x5107E0, kFrameSetup2, "xxx????x"},
    {0x409950, kFrameSetup2, "xxx????x"},
    {0x50E210, kFrameSetup, "xxxxxxxxx"},
    {0x50BF00, {"\x56\x8B\xF1\x8B\x46\x04\xC7\x46\x34", 9}, "xxxxxxxxx"},
};

void CheckEntries() {
    for (const Signature& signature : kSignatures) {
        const bool moved = ide_version::Current() != ide_version::Id::k595;
        const bool changed = moved && !entries::Unchanged(signature.address);  // 上面的机器码是 5.95 的
        const auto* code = reinterpret_cast<const char*>(signature.address);
        for (std::size_t i = 0; i < signature.mask.size(); ++i) {
            if (moved ? changed : signature.mask[i] == 'x' && code[i] != signature.bytes[i]) {
                char message[140];
                std::snprintf(message, sizeof(message), "内部入口 0x%08X 和预期不同，可能被其他插件改过，不能修改窗口",
                              static_cast<unsigned>(signature.address));
                throw Error(Reason::kDisabled, message);
            }
        }
    }
}

// ---------------------------------------------------------------- 工具

// 写入中途 IDE 出错。不马上停用读写功能，先恢复原状并核对，再由 WriteForm 决定。
struct Crash {
    const char* action;
    DWORD code;
};

template <class Work>
void Guard(const char* action, Work work) {
    if (const DWORD code = guard::Run(std::move(work))) {
        throw Crash{action, code};
    }
}

// IDE 用的 CString。
class String {
public:
    explicit String(const std::string& text) { entries::InitString(&text_, text.c_str()); }
    ~String() { entries::FreeString(&text_); }
    String(const String&) = delete;
    String& operator=(const String&) = delete;
    const void* get() const { return &text_; }

private:
    const char* text_ = nullptr;
};

class Buffer {
public:
    Buffer() { entries::InitBuffer(&buffer_); }
    ~Buffer() { entries::FreeBuffer(&buffer_); }
    Buffer(const Buffer&) = delete;
    Buffer& operator=(const Buffer&) = delete;
    entries::Buffer* get() { return &buffer_; }
    std::string_view text() const { return {buffer_.length ? buffer_.data : "", buffer_.length}; }
    void add(const void* data, std::size_t size) { entries::AppendBuffer(&buffer_, data, static_cast<int>(size)); }

private:
    entries::Buffer buffer_;
};

void* FormObject(std::uint32_t id) {
    return Table(Part(kForms)).find(id);
}

void* RecordsOf(void* form) {
    return &Field<std::byte>(form, kFormRecords);
}

void* DesignerOf(const void* form) {
    for (int i = 0; i < At<int>(0x675B38); ++i) {
        void* const editor = At<void* const*>(0x675B34)[i];
        const auto& view = Field<entries::PageView>(editor, 0);
        if (view.type == static_cast<std::uint32_t>(PageType::kForm) && view.form == form) {
            return editor;
        }
    }
    return nullptr;
}

// 一个窗口全部记录的原始字节。IDE 的函数写到一半出错时，撤销记录里没有那半步，只能整块写回去。
struct RawRecords {
    int count = 0;
    std::string bytes;
};

RawRecords TakeRaw(void* form) {
    const auto& records = *static_cast<const Collection*>(RecordsOf(form));
    return {records.count, records.data.length ? std::string(records.data.data, records.data.length) : std::string()};
}

// 设计器开着时先关掉：它手里的活动组件已经和记录对不上了。
void PutRaw(void* form, const RawRecords& raw) {
    if (DesignerOf(form)) {
        CloseEditors(kHost, static_cast<int>(PageType::kForm), form);
    }
    auto& records = *static_cast<Collection*>(RecordsOf(form));
    entries::FreeBuffer(&records.data);
    entries::AppendBuffer(&records.data, raw.bytes.data(), static_cast<int>(raw.bytes.size()));
    records.count = raw.count;
}

// 一条撤销记录。拼好了一次写进去，中途出错也不会留下半条。
void AddUndoRecord(std::uint16_t type, const std::string& body) {
    const auto size = static_cast<std::uint32_t>(body.size());
    std::string record(reinterpret_cast<const char*>(&type), sizeof(type));
    record.append(reinterpret_cast<const char*>(&size), sizeof(size)).append(body);
    entries::AppendBuffer(&Field<entries::Buffer>(entries::kUndo, kPendingUndo), record.data(), static_cast<int>(record.size()));
}

std::string Numbers(std::initializer_list<std::uint32_t> values) {
    return {reinterpret_cast<const char*>(values.begin()), values.size() * sizeof(std::uint32_t)};
}

// 开始一步撤销。视图状态写成“这个窗口的设计器，选中窗口自己”，用户撤销时 IDE 就会打开它，
// 这样记录里的活动组件指针也会全部重建，再往前撤销他自己在设计器里做的修改时，不会用到已经失效的指针。
void BeginFormStep(std::uint32_t form) {
    Buffer view;
    const char type = static_cast<char>(PageType::kForm);
    view.add(&type, sizeof(type));
    view.add(&form, sizeof(form));
    BeginOwnStep(view.get());
}

void CommitFormStep(std::uint32_t form) {
    Buffer view;
    const char type = static_cast<char>(PageType::kForm);
    view.add(&type, sizeof(type));
    view.add(&form, sizeof(form));
    entries::CommitUndo(entries::kUndo, view.get());
}

// ---------------------------------------------------------------- 设计器里的活动组件

// 一个窗口的组件记录。
class ItemRecords {
public:
    explicit ItemRecords(void* form) : form_(form) {}

    // 没有这个组件时返回空。
    char* Pointer(std::uint32_t id) const {
        const FormRecords records(form_);
        const auto* const found = std::find(records.ids, records.ids + records.count, id);
        return found == records.ids + records.count
                   ? nullptr
                   : const_cast<char*>(records.at(static_cast<std::uint32_t>(found - records.ids)).data());
    }

    Item Read(std::uint32_t id) const {
        Item item;
        const FormRecords records(form_);
        const auto* const found = std::find(records.ids, records.ids + records.count, id);
        form_format::Parse(records.at(static_cast<std::uint32_t>(found - records.ids)), item);
        return item;
    }

    // 子组件个数在记录里的位置。
    static int CountOffset(const Item& item) {
        constexpr std::size_t kHead = 24;  // 类型和保留字节
        return static_cast<int>(kHead + item.name.size() + 1 + item.comment.size() + 1 + kToChildren);
    }

    void SetLive(std::uint32_t id, std::uint32_t live) const {
        Field<std::uint32_t>(Pointer(id), static_cast<std::size_t>(CountOffset(Read(id)) - kToChildren)) = live;
    }

    static HWND Window(const Item& item) {
        return item.live ? Field<HWND>(reinterpret_cast<const void*>(item.live), kWindowHandle) : nullptr;
    }

    HWND Root() const { return Window(Read(FormRecords(form_).ids[0])); }

private:
    static constexpr std::size_t kToChildren = 28;  // 从活动组件指针到子组件个数：指针、位置、大小、保留、父组件
    void* const form_;
};

// 设计器开着时不能销毁的活动组件：窗口自己，和扩展界面支持库的组件。
//
// 扩展界面的组件里，一个窗口上最先创建的那个销毁时，会把窗口也销毁，设计器就没了。窗口自己要是重新创建过，旧的组件都还
// 认原来的窗口，下一个创建的又成了新窗口上最先创建的。从外面看不出是哪一个，所以不去猜：这些组件一个都不销毁，窗口自己
// 也不重新创建。属性变了就地改；组件删掉了就藏起来，又加回来时接着用，设计器关闭时一起销毁。
//
// 用法：改记录之前建立，记录改好以后、设计器重建之前调用 PutBack。设计器没有打开时什么都不做。
class KeptUnits {
public:
    KeptUnits(void* form, std::uint32_t form_id)
        : form_(form), form_id_(form_id), designer_(DesignerOf(form)), items_(form) {
        std::erase_if(hidden_, [](const auto& each) { return !IsWindow(each.second.window); });  // 设计器关掉了
        const FormRecords records(form);
        for (std::uint32_t i = 0; designer_ && i < records.count; ++i) {
            Item item;
            if (form_format::Parse(records.at(i), item) && !item.is_menu() && item.live && (i == 0 || units::OwnsParent(item.type))) {
                const HWND window = ItemRecords::Window(item);
                root_ = i == 0 ? window : root_;
                units_.emplace(records.ids[i], Unit{std::move(item), window});
            }
        }
    }

    void* designer() const { return designer_; }
    bool contains(std::uint32_t id) const { return units_.contains(id); }
    // 就地改过属性，或者重新拿出来用的。
    bool changed(std::uint32_t id) const { return changed_.contains(id); }
    bool any_changed() const { return !changed_.empty(); }
    // 有的就地改不了，还没有活动组件，要由 IDE 重建设计器来创建。
    bool incomplete() const { return incomplete_; }

    // 返回 false 表示窗口自己没能改成新的样子，要关掉设计器。
    bool PutBack() {
        bool good = true;
        const FormRecords records(form_);
        std::set<std::uint32_t> used;
        for (std::uint32_t i = 0; designer_ && i < records.count; ++i) {
            const std::uint32_t id = records.ids[i];
            Item item;
            if (!form_format::Parse(records.at(i), item) || item.is_menu()) {
                continue;
            }
            if (item.live) {
                used.insert(id);
                continue;
            }
            const bool seen = units_.contains(id);
            Units& from = seen ? units_ : hidden_;
            const auto found = from.find(id);
            if (found == from.end() || found->second.item.type != item.type) {
                continue;
            }
            const Item& old = found->second.item;
            const HWND window = found->second.window;
            if (!seen && !IsChild(root_, window)) {  // 那时的设计器已经关掉了
                from.erase(found);
                continue;
            }
            const bool same = old.data == item.data ||
                              ChangeLiveUnit({form_id_, id, old.type, old.width, old.height, old.data}, item.data, old.live);
            if (!same && i > 0) {  // 就地改不了，藏起来，让设计器另外创建一个
                Hide(window);
                from.erase(found);
                incomplete_ = true;
                continue;
            }
            good = good && same;
            items_.SetLive(id, old.live);
            used.insert(id);
            changed_.insert(id);
            if (!seen) {
                ShowWindow(window, SW_SHOWNA);
                from.erase(found);
            }
        }
        for (const auto& [id, unit] : units_) {
            if (!used.contains(id)) {
                Hide(unit.window);
                hidden_.insert_or_assign(id, unit);
            }
        }
        return good;
    }

    // 设计器刷新好以后调用。扩展界面里最先创建的那个，支持库总让它铺满窗口，不管记录里的位置。只有“窗口EX”应该这样，
    // 别的就藏起来，返回 true 时要再重建一次设计器：新创建的不是最先的，位置就对了。每个设计器只会有一个。
    bool HideMisplaced() {
        std::erase_if(fixed_, [](HWND root) { return !IsWindow(root); });
        const FormRecords records(form_);
        for (std::uint32_t i = 1; !fixed_.contains(root_) && i < records.count; ++i) {
            Item item;
            if (!form_format::Parse(records.at(i), item) || item.is_menu() || !units::OwnsParent(item.type) ||
                units::CoversWindow(item.type) || (item.parent && units::OwnsParent(items_.Read(item.parent).type))) {
                continue;
            }
            const HWND window = ItemRecords::Window(item);
            RECT place{};
            GetWindowRect(window, &place);
            MapWindowPoints(nullptr, GetParent(window), reinterpret_cast<POINT*>(&place), 1);
            if (place.left != item.left || place.top != item.top + (item.parent ? 0 : GetMenuHeight(designer_))) {
                Hide(window);
                items_.SetLive(records.ids[i], 0);
                units_.erase(records.ids[i]);
                changed_.insert(records.ids[i]);
                fixed_.insert(root_);
                return true;
            }
        }
        return false;
    }

    // IDE 撤销或重做一步时用，记录刚改好，还没有刷新设计器。context 是它这一步要做的事。
    void PutBack(char* context) {
        if (FormObject(form_id_) != form_ || DesignerOf(form_) != designer_) {
            return;  // 窗口没有了
        }
        const auto& doomed = Field<entries::Buffer>(context, kDoomedWindows);
        for (std::size_t i = 0; i < doomed.length / sizeof(HWND); ++i) {
            HWND& window = reinterpret_cast<HWND*>(doomed.data)[i];
            if (std::ranges::any_of(units_, [&](const auto& each) { return each.second.window == window; })) {
                window = nullptr;
            }
        }
        PutBack();
        if (any_changed()) {  // 让它也校正位置和大小
            entries::AppendBuffer(&Field<entries::Buffer>(context, kMovedForms), &form_id_, sizeof(form_id_));
        }
    }

private:
    static constexpr std::size_t kMovedForms = 0x2C;     // 组件位置变了的窗口，编号
    static constexpr std::size_t kDoomedWindows = 0x90;  // 最后要销毁的活动组件，窗口句柄
    struct Unit {
        Item item;
        HWND window;
    };
    using Units = std::map<std::uint32_t, Unit>;

    // 它的容器可能会被销毁，所以移到窗口上。
    void Hide(HWND window) const {
        ShowWindow(window, SW_HIDE);
        SetParent(window, root_);
    }

    inline static Units hidden_;  // 组件编号在整个工程里不重复
    inline static std::set<HWND> fixed_;  // 做过 HideMisplaced 的设计器

    void* const form_;
    const std::uint32_t form_id_;
    void* const designer_;
    const ItemRecords items_;
    HWND root_ = nullptr;
    Units units_;
    std::set<std::uint32_t> changed_;
    bool incomplete_ = false;
};

// 设计器开着，但有组件没有显示出来：IDE 刚弹过“创建组件失败”，用户删掉了扩展界面里最先创建的那个，窗口跟着没了，或者
// 支持库自己关掉了组件的窗口。这时 IDE 的刷新函数会用到空指针或者已经释放的组件，例如 0x5193E0 不检查组件有没有上级窗口。
bool DesignerIsBroken(void* form) {
    bool broken = false;
    const DWORD code = guard::Run([&] {
        const FormRecords records(form);
        for (std::uint32_t i = 0; i < records.count && !broken; ++i) {
            Item item;
            if (form_format::Parse(records.at(i), item) && !item.is_menu()) {
                const HWND window = ItemRecords::Window(item);
                broken = i == 0 ? !IsWindow(window) : !GetParent(window);
            }
        }
    });
    return broken || code != 0;
}

// ---------------------------------------------------------------- 用户撤销

struct TouchedItem {
    std::uint32_t form;
    std::uint32_t id;
};

// IDE 撤销或重做下一步时，会换掉活动组件的那些组件，不包括现在还没有的。
std::vector<TouchedItem> ItemsInNextStep(bool undo) {
    constexpr std::size_t kHead = 6;  // 每条记录是 2 字节类型、4 字节长度、内容
    constexpr std::uint16_t kBegin = 1;
    const auto& log = Field<entries::Buffer>(entries::kUndo, 0x0C);
    const auto position = static_cast<std::uint32_t>(std::max(At<int>(kUndoPosition), 0));
    std::vector<TouchedItem> items;
    for (std::uint32_t at = undo ? 0 : position; at + kHead <= (undo ? position : log.length);) {
        const auto type = Field<std::uint16_t>(log.data + at, 0);
        const auto number = [&](std::size_t index) { return Field<std::uint32_t>(log.data + at, kHead + 4 * index); };
        if (type == kBegin) {
            if (!undo && at != position) {
                break;
            }
            items.clear();
        } else if (type == kInsertItem || type == kRemoveItem) {
            items.push_back({number(0), number(1)});
        } else if (type == kPasteItems) {
            if (const void* const form = FormObject(number(0))) {
                const FormRecords records(form);
                items.push_back({number(0), 0});
                for (std::uint32_t i = number(1); i < std::min(number(1) + number(2), records.count); ++i) {
                    items.push_back({number(0), records.ids[i]});
                }
            }
        }
        at += static_cast<std::uint32_t>(kHead) + Field<std::uint32_t>(log.data + at, 2);
    }
    return items;
}

// 撤销和重做由 IDE 执行，它会销毁和重新创建活动组件，所以前后要用 KeptUnits。挂在改记录的那两个函数上：
// 改好记录以后，它们的调用者才刷新设计器。
using StepRecords = int(__fastcall*)(void* undo, void*, void* change, char* context, entries::Buffer* view);
StepRecords undo_records = reinterpret_cast<StepRecords>(ide_version::Moved(0x50C190));
StepRecords redo_records = reinterpret_cast<StepRecords>(ide_version::Moved(0x50C2C0));

// 撤销和重做可能删掉正选中的组件。同一步里菜单也变了时，窗口大小一变设计器就在 IDE 的撤销函数里马上重画，那时组件的记录已经
// 没了，选中的组件却还没有更新，画选框时会用到空的记录而崩溃，例如一步里加了选择夹（加好后是选中的）和菜单，然后撤销。
// 所以这一步涉及的组件先不选中，做完再把还在的选回来。
class PausedSelection {
public:
    PausedSelection(void* form, const std::vector<TouchedItem>& touched) : designer_(DesignerOf(form)) {
        if (!designer_) {
            return;
        }
        const auto& selection = Field<entries::Buffer>(designer_, kSelection);
        const auto* const ids = reinterpret_cast<const std::uint32_t*>(selection.data);
        selected_.assign(ids, ids + selection.length / sizeof(std::uint32_t));
        std::vector<std::uint32_t> rest = selected_;
        paused_ = std::erase_if(rest, [&](std::uint32_t id) { return std::ranges::find(touched, id, &TouchedItem::id) != touched.end(); }) > 0;
        if (paused_) {
            Select(rest);
        }
    }
    // form 是撤销以后的同一个窗口，没有了就是空的。
    void Resume(const void* form) {
        if (!paused_ || !form || DesignerOf(form) != designer_) {
            return;
        }
        const FormRecords records(form);
        std::erase_if(selected_, [&](std::uint32_t id) {
            return std::find(records.ids, records.ids + records.count, id) == records.ids + records.count;
        });
        Select(selected_);
    }

private:
    void Select(const std::vector<std::uint32_t>& ids) const {
        auto& selection = Field<entries::Buffer>(designer_, kSelection);
        entries::FreeBuffer(&selection);
        entries::AppendBuffer(&selection, ids.data(), static_cast<int>(ids.size() * sizeof(std::uint32_t)));
        Field<int>(designer_, kFormSelected) = ids.empty();
    }

    void* const designer_;
    std::vector<std::uint32_t> selected_;
    bool paused_ = false;
};

int Step(bool undo, void* log, void* change, char* context, entries::Buffer* view) {
    std::list<KeptUnits> kept;
    std::list<std::pair<std::uint32_t, PausedSelection>> paused;
    guard::Run([&] {
        std::set<std::uint32_t> forms;
        const std::vector<TouchedItem> touched = ItemsInNextStep(undo);
        for (const TouchedItem& item : touched) {
            void* const form = FormObject(item.form);
            if (!form) {
                continue;
            }
            if (forms.insert(item.form).second && DesignerOf(form) && DesignerIsBroken(form)) {
                CloseEditors(kHost, static_cast<int>(PageType::kForm), form);  // 撤销以后 IDE 会重新打开，就好了
            }
            // 设计器关着时活动组件的指针是失效的，IDE 照样会用。
            if (const ItemRecords items(form); !DesignerOf(form) && items.Pointer(item.id) && !items.Read(item.id).is_menu()) {
                items.SetLive(item.id, 0);
            }
        }
        for (const std::uint32_t id : forms) {
            kept.emplace_back(FormObject(id), id);
            paused.emplace_back(std::piecewise_construct, std::forward_as_tuple(id),
                                std::forward_as_tuple(FormObject(id), touched));
        }
    });
    const int done = (undo ? undo_records : redo_records)(log, nullptr, change, context, view);
    guard::Run([&] {
        for (auto& [id, selection] : paused) {
            selection.Resume(FormObject(id));
        }
    });
    for (KeptUnits& units : kept) {
        guard::Run([&] { units.PutBack(context); });
    }
    return done;
}

int __fastcall OnUndo(void* log, void*, void* change, char* context, entries::Buffer* view) {
    return Step(true, log, change, context, view);
}

int __fastcall OnRedo(void* log, void*, void* change, char* context, entries::Buffer* view) {
    return Step(false, log, change, context, view);
}

// 第一次修改窗口时才挂上。
void WatchUndo() {
    static bool watching = false;
    if (watching) {
        return;
    }
    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());
    DetourAttach(reinterpret_cast<void**>(&undo_records), reinterpret_cast<void*>(OnUndo));
    DetourAttach(reinterpret_cast<void**>(&redo_records), reinterpret_cast<void*>(OnRedo));
    watching = DetourTransactionCommit() == NO_ERROR;
    if (!watching) {
        throw Error(Reason::kFailed, "不能接管 IDE 的撤销，没有修改");
    }
    KeepLoaded();
}

// ---------------------------------------------------------------- 改组件记录

// 把一个窗口的记录改成要求的样子。要在撤销事务里、放在 Protect 里。
class ContentWriter {
public:
    ContentWriter(void* form, std::uint32_t form_id)
        : form_(form), form_id_(form_id), items_(form), kept_(form, form_id), designer_(kept_.designer()) {
        if (designer_) {
            const auto& selection = Field<entries::Buffer>(designer_, kSelection);
            const auto* const ids = reinterpret_cast<const std::uint32_t*>(selection.data);
            selected_.assign(ids, ids + selection.length / sizeof(std::uint32_t));
        }
    }

    // 返回设计器没能重建的组件类型，0 表示都成功了。
    std::uint32_t Write(const FormContent& wanted) {
        if (Text(form_, kFormComment) != wanted.comment) {
            SetItemText(form_, form_id_, 0, String(wanted.comment).get(), 1);
        }
        WriteMenus(wanted);
        WriteComponents(wanted);
        Refresh();
        return failed_;
    }

private:
    struct Entry {
        std::uint32_t id;
        std::string record;  // 活动组件指针是 0
        Item item;
    };
    static std::vector<Entry> Entries(const std::vector<std::uint32_t>& ids, const std::vector<std::string>& records) {
        std::vector<Entry> entries;
        for (std::size_t i = 0; i < ids.size(); ++i) {
            Entry entry{ids[i], records[i], {}};
            form_format::Parse(entry.record, entry.item);
            entries.push_back(std::move(entry));
        }
        return entries;
    }
    std::vector<Entry> Current() const {
        const FormRecords records(form_);
        std::vector<std::uint32_t> ids;
        std::vector<std::string> bytes;
        for (std::uint32_t i = 0; i < records.count; ++i) {
            ids.push_back(records.ids[i]);
            bytes.push_back(form_format::WithoutLive(records.at(i)));
        }
        return Entries(ids, bytes);
    }

    char* Pointer(std::uint32_t id) const { return items_.Pointer(id); }
    static int CountOffset(const Item& item) { return ItemRecords::CountOffset(item); }

    Collection MakeCollection(Buffer& data, const std::vector<const Entry*>& entries) const {
        std::string head;
        std::string body;
        for (const Entry* entry : entries) {
            head += Numbers({entry->id});
        }
        for (const Entry* entry : entries) {
            head += Numbers({static_cast<std::uint32_t>(body.size())});
            body += Numbers({static_cast<std::uint32_t>(entry->record.size())}) + entry->record;
        }
        data.add(head.data(), head.size());
        data.add(body.data(), body.size());
        return {kFormCollectionVtable, static_cast<int>(entries.size()), *data.get(), kProject};
    }

    void WriteMenus(const FormContent& wanted) {
        const std::vector<Entry> now = Current();
        const std::vector<Entry> then = Entries(wanted.ids, wanted.records);
        const auto is_menu = [](const Entry& entry) { return entry.item.is_menu(); };
        const auto first = std::ranges::find_if(now, is_menu);
        const auto last = std::find_if_not(first, now.end(), is_menu);
        std::vector<const Entry*> menus;
        for (const Entry& entry : then) {
            if (is_menu(entry)) {
                menus.push_back(&entry);
            }
        }
        if (std::equal(first, last, menus.begin(), menus.end(), [](const Entry& a, const Entry* b) {
                return a.id == b->id && a.record == b->record;
            })) {
            return;
        }
        // 整段替换，和 IDE 的菜单编辑器相同。名称的改动另外做，所以最后的改名列表是空的，只有一个 0。
        const int index = first == now.end() ? 1 : static_cast<int>(first - now.begin());
        const int removed = static_cast<int>(last - first);
        const int added = static_cast<int>(menus.size());
        Buffer old_data;
        Buffer new_data;
        Buffer records;
        const Collection source = MakeCollection(records, menus);
        if (removed) {
            SerializeRange(RecordsOf(form_), index, removed, old_data.get());
        }
        if (added) {
            SerializeRange(&source, 0, added, new_data.get());
        }
        std::string body = Numbers({form_id_, static_cast<std::uint32_t>(index), static_cast<std::uint32_t>(removed),
                                    static_cast<std::uint32_t>(added), static_cast<std::uint32_t>(old_data.text().size()),
                                    static_cast<std::uint32_t>(new_data.text().size())});
        body.append(old_data.text()).append(new_data.text()).append(1, '\0');
        AddUndoRecord(kReplaceMenus, body);
        if (removed) {
            RemoveRange(RecordsOf(form_), index, index + removed - 1);
        }
        if (added) {
            InsertRecords(RecordsOf(form_), index, &source, 0, added);
        }
        menu_changed_ = true;
    }

    // 从 now 里选出尽量多的、先后不用动的组件。窗口自己和菜单总是不动。
    static std::set<std::uint32_t> Unmoved(const std::vector<Entry>& now, const std::vector<Entry>& then) {
        std::map<std::uint32_t, int> places;
        int pivot = 0;  // 最后一个不动的：最后一个菜单，没有菜单时是窗口自己
        for (std::size_t i = 0; i < then.size(); ++i) {
            places[then[i].id] = static_cast<int>(i);
            pivot = then[i].item.is_menu() ? static_cast<int>(i) : pivot;
        }
        std::set<std::uint32_t> kept;
        std::vector<std::pair<std::uint32_t, int>> side[2];  // 菜单前面的和后面的，分别是（编号，以后的位置）
        bool after = false;
        const bool has_menu = then[static_cast<std::size_t>(pivot)].item.is_menu();
        for (std::size_t i = 0; i < now.size(); ++i) {
            const bool fixed = i == 0 || now[i].item.is_menu();
            after = after || now[i].item.is_menu() || (!has_menu && i == 0);
            const auto place = places.find(now[i].id);
            if (fixed) {
                kept.insert(now[i].id);
            } else if (place != places.end() && (place->second > pivot) == after) {
                side[after].emplace_back(place->first, place->second);
            }
        }
        for (const auto& items : side) {  // 最长递增子序列
            std::vector<int> length(items.size(), 1);
            std::vector<int> previous(items.size(), -1);
            int best = items.empty() ? -1 : 0;
            for (int i = 0; i < static_cast<int>(items.size()); ++i) {
                const auto at = static_cast<std::size_t>(i);
                for (int j = 0; j < i; ++j) {
                    const auto from = static_cast<std::size_t>(j);
                    if (items[from].second < items[at].second && length[from] + 1 > length[at]) {
                        length[at] = length[from] + 1;
                        previous[at] = j;
                    }
                }
                best = length[at] > length[static_cast<std::size_t>(best)] ? i : best;
            }
            for (; best >= 0; best = previous[static_cast<std::size_t>(best)]) {
                kept.insert(items[static_cast<std::size_t>(best)].first);
            }
        }
        return kept;
    }

    void WriteComponents(const FormContent& wanted) {
        const std::vector<Entry> now = Current();
        const std::vector<Entry> then = Entries(wanted.ids, wanted.records);
        std::map<std::uint32_t, const Entry*> old_items;
        std::map<std::uint32_t, const Entry*> new_items;
        for (const Entry& entry : now) {
            old_items[entry.id] = &entry;
        }
        for (const Entry& entry : then) {
            new_items[entry.id] = &entry;
        }

        // 要先删掉再插入的。换掉内容也是这样做，编号不变。
        std::set<std::uint32_t> out;
        const std::set<std::uint32_t> kept = Unmoved(now, then);
        const auto common = [&](std::uint32_t id) { return old_items.contains(id) && new_items.contains(id); };
        for (const Entry& entry : now) {
            const auto found = new_items.find(entry.id);
            if (!kept.contains(entry.id) || found == new_items.end() || entry.item.parent != found->second->item.parent ||
                entry.item.data != found->second->item.data || entry.item.name != found->second->item.name ||
                entry.item.type != found->second->item.type) {
                out.insert(entry.id);
            }
        }
        const std::set<std::uint32_t> content_changed = out;  // 到这里为止都是因为自己的内容变了
        // 留在原处的容器，它的子组件表靠子组件的增减来改，这样设计器不用重建容器。换了子夹的子组件也要删掉再插入。
        // 只靠增减得不到要求的表时，把容器整个换掉。
        const auto moves = [&](std::uint32_t child) { return !common(child) || out.contains(child); };
        for (bool changed = true; changed;) {
            changed = false;
            for (const Entry& entry : now) {
                if (!common(entry.id) || out.contains(entry.id)) {
                    continue;
                }
                const Item& before = entry.item;
                const Item& after = new_items[entry.id]->item;
                if (before.children == after.children) {
                    continue;
                }
                for (const std::uint32_t child : before.children) {
                    if (child && !moves(child) && form_format::TabOf(before, child) != form_format::TabOf(after, child)) {
                        out.insert(child);
                        changed = true;
                    }
                }
                const auto rest = [&](std::vector<std::uint32_t> children) {
                    std::erase_if(children, [&](std::uint32_t child) { return child && moves(child); });
                    return children;
                };
                if (rest(before.children) != rest(after.children)) {
                    out.insert(entry.id);
                    changed = true;
                }
            }
        }
        const auto linked = [&](std::uint32_t parent) { return parent && common(parent) && !out.contains(parent); };

        for (std::size_t i = now.size(); i-- > 0;) {
            if (out.contains(now[i].id)) {
                Remove(now[i].id, linked(now[i].item.parent) ? now[i].item.parent : 0);
            }
        }
        for (std::size_t i = 0; i < then.size(); ++i) {
            if (moves(then[i].id)) {
                const std::uint32_t parent = linked(then[i].item.parent) ? then[i].item.parent : 0;
                Insert(static_cast<int>(i), then[i], parent, parent ? new_items[parent]->item.children : std::vector<std::uint32_t>());
            }
        }
        for (const Entry& entry : now) {
            if (common(entry.id) && !out.contains(entry.id) && !entry.item.is_menu()) {
                SetFields(entry.id, entry.item, new_items[entry.id]->item);
            }
        }
        items_changed_ = std::ranges::any_of(then, [&](const Entry& entry) { return !old_items.contains(entry.id); }) ||
                         std::ranges::any_of(now, [&](const Entry& entry) { return !new_items.contains(entry.id); });
        rebuild_ = std::ranges::any_of(out, [&](std::uint32_t id) {
            const LIB_DATA_TYPE_INFO* const type = common(id) ? FindComponentType(new_items[id]->item.type) : nullptr;
            const bool same_place = type && kept.contains(id) && content_changed.contains(id) &&
                                    old_items[id]->item.parent == new_items[id]->item.parent;
            if (same_place && kept_.contains(id)) {
                return false;  // 就地改
            }
            const bool simple = same_place && !(type->m_dwState & (LDT_IS_CONTAINER | LDT_IS_TAB_UNIT));
            if (simple) {
                recreated_.push_back(id);
            }
            return !simple;
        }) || items_changed_;
    }

    void AddItemRecord(std::uint16_t type, std::uint32_t id, std::uint32_t parent, int offset) const {
        Buffer data;
        const int index = SerializeRecord(RecordsOf(form_), id, data.get());
        AddUndoRecord(type, Numbers({form_id_, id, static_cast<std::uint32_t>(index), parent, static_cast<std::uint32_t>(offset)})
                                .append(data.text()));
    }

    Item Read(std::uint32_t id) const { return items_.Read(id); }

    // parent 不为 0 时，同时从它的子组件表里去掉。
    void Remove(std::uint32_t id, std::uint32_t parent) {
        if (const Item item = Read(id); designer_ && item.live && !kept_.contains(id)) {
            doomed_.push_back({id, ItemRecords::Window(item), item.type});
        }
        int offset = -1;
        if (parent) {
            const Item owner = Read(parent);
            const auto at = std::ranges::find(owner.children, id) - owner.children.begin();
            const int count = CountOffset(owner);
            offset = count + 4 + 4 * static_cast<int>(at);
            --Field<int>(Pointer(parent), static_cast<std::size_t>(count));
            RemoveBytes(RecordsOf(form_), parent, offset, 4);
        }
        AddItemRecord(kRemoveItem, id, parent, offset);
        RemoveRecord(RecordsOf(form_), id);
    }

    // siblings 是父组件最后的子组件表。
    void Insert(int index, const Entry& entry, std::uint32_t parent, const std::vector<std::uint32_t>& siblings) {
        Buffer data;
        const Collection source = MakeCollection(data, {&entry});
        InsertRecords(RecordsOf(form_), index, &source, 0, 1);
        int offset = -1;
        if (parent) {
            const Item owner = Read(parent);
            int at = 0;
            for (const std::uint32_t sibling : siblings) {
                if (sibling == entry.id) {
                    break;
                }
                at += sibling == 0 || std::ranges::find(owner.children, sibling) != owner.children.end();
            }
            const int count = CountOffset(owner);
            offset = count + 4 + 4 * at;
            ++Field<int>(Pointer(parent), static_cast<std::size_t>(count));
            InsertBytes(RecordsOf(form_), parent, offset, &entry.id, 4);
        }
        AddItemRecord(kInsertItem, entry.id, parent, offset);
    }

    void SetFields(std::uint32_t id, const Item& old, const Item& wanted) {
        const std::pair<int, int> geometry[] = {
            {old.left, wanted.left}, {old.top, wanted.top}, {old.width, wanted.width}, {old.height, wanted.height}};
        for (int i = 0; i < 4; ++i) {
            if (geometry[i].first != geometry[i].second) {
                SetGeometry(form_, form_id_, id, geometry[i].second, -3 - i);
                moved_ = true;
            }
        }
        constexpr std::pair<std::uint32_t, int> kStates[] = {{form_format::kVisible, -8},
                                                            {form_format::kDisabled, -9},
                                                            {form_format::kTabStop, -11},
                                                            {form_format::kLocked, static_cast<int>(0x80000000)}};
        for (const auto& [flag, property] : kStates) {
            if ((old.state ^ wanted.state) & flag) {
                SetState(form_, form_id_, id, property, (wanted.state & flag) != 0);
            }
        }
        if (old.tab_index != wanted.tab_index) {
            SetTabIndex(form_, form_id_, id, wanted.tab_index);
        }
        if (old.cursor != wanted.cursor) {
            SetCursorData(form_, form_id_, id, wanted.cursor.data(), static_cast<int>(wanted.cursor.size()));
        }
        if (old.comment != wanted.comment) {
            SetItemText(form_, form_id_, id, String(wanted.comment).get(), 1);
        }
        if (old.tag != wanted.tag) {
            SetItemText(form_, form_id_, id, String(wanted.tag).get(), 2);
        }
    }

    // 只为换了内容的组件重新创建活动组件，其他的都不动，步骤和 IDE 改属性后需要重建时（0x4AF620）相同。
    bool RecreateUnits() {
        for (const std::uint32_t id : recreated_) {
            const Item item = Read(id);
            const LIB_DATA_TYPE_INFO* const type = FindComponentType(item.type);
            const auto create = type ? units::Interface<PFN_CREATE_UNIT>(*type, ITF_CREATE_UNIT) : nullptr;
            const HWND parent = item.parent ? ItemRecords::Window(Read(item.parent)) : items_.Root();
            if (!create || !parent) {
                return false;
            }
            const HWND view = Field<HWND>(designer_, kWindowHandle);
            int& next = Field<int>(designer_, kNextControlId);
            std::string data = item.data;
            const HUNIT unit = create(data.empty() ? nullptr : reinterpret_cast<LPBYTE>(data.data()), static_cast<INT>(data.size()), 0,
                                      parent, static_cast<UINT>(next), nullptr, item.left,
                                      item.top + (item.parent ? 0 : GetMenuHeight(designer_)), item.width, item.height, form_id_, id,
                                      view, TRUE);
            next += 50;
            if (!unit) {
                return false;
            }
            items_.SetLive(id, static_cast<std::uint32_t>(unit));
            const HWND window = ItemRecords::Window(Read(id));
            RestackUnit(designer_, id);
            SendMessageA(window, 0x806F, 0, 0);  // IDE 创建组件以后都发这两个
            SendMessageA(window, 0x8076, 0, 0);
            const auto old = std::ranges::find(doomed_, id, &OldUnit::id);
            if (old == doomed_.end() || GetWindowLongW(old->window, GWL_STYLE) & WS_VISIBLE) {
                ShowWindow(window, SW_SHOWNA);
            }
        }
        return true;
    }

    // 设计器开着时让它跟上，顺序和 IDE 撤销后的刷新（0x4AE040）相同：先为新记录创建组件，容器里的子组件会移到新容器里，
    // 最后才销毁旧的。和它不同的是，没有受影响的部分不刷新：组件多的窗口，光是重新填属性表和重画代码页就要几百毫秒。
    void Refresh() {
        if (!kept_.PutBack()) {
            failed_ = form_format::kWindowType;
            return;
        }
        if (designer_ && (rebuild_ || !recreated_.empty() || kept_.any_changed() || kept_.incomplete() || menu_changed_ || moved_)) {
            if (rebuild_ || kept_.incomplete() ? !RebuildDesigner(designer_, 0, 0) : !RecreateUnits()) {
                failed_ = FirstWithoutLive();
                DropErrorBox();
                return;
            }
            if (menu_changed_) {
                RebuildMenu(designer_);
            }
            SyncGeometry(designer_);
            if (kept_.HideMisplaced()) {
                RebuildDesigner(designer_, 0, 0);
                SyncGeometry(designer_);
            }
            const HWND root = items_.Root();
            for (auto old = doomed_.rbegin(); old != doomed_.rend(); ++old) {  // 子组件在容器前面
                if (IsWindow(old->window)) {
                    DestroyWindow(old->window);
                }
                if (!IsWindow(root)) {
                    failed_ = old->type;
                    return;
                }
            }
            RestoreSelection();
        }
        entries::RefreshEditors(kHost, static_cast<int>(PageType::kForm), form_, 0, 0);
    }

    // 还在的组件保持选中，都不在了就选中窗口自己。属性表里正显示着被换掉的组件时才重新填。
    void RestoreSelection() {
        const auto replaced = [&](std::uint32_t id) {
            return kept_.changed(id) || std::ranges::find(doomed_, id, &OldUnit::id) != doomed_.end();
        };
        bool refill = items_changed_ || menu_changed_ || std::ranges::any_of(selected_, replaced) ||
                      (selected_.empty() && kept_.changed(FormRecords(form_).ids[0]));
        if (std::erase_if(selected_, [&](std::uint32_t id) { return !Pointer(id); }) > 0) {
            refill = true;
            auto& selection = Field<entries::Buffer>(designer_, kSelection);
            entries::FreeBuffer(&selection);
            entries::AppendBuffer(&selection, selected_.data(), static_cast<int>(selected_.size() * sizeof(std::uint32_t)));
            Field<int>(designer_, kFormSelected) = selected_.empty();
        }
        char* const frame = At<char*>(kMainFrame);
        void* const shown = Field<void*>(frame, kCurrentDesigner);
        if (refill && shown == designer_) {
            // 填组件列表时不让它逐条重画。
            const HWND list = Field<HWND>(frame + kPropertyPane, kPaneList);
            SendMessageW(list, WM_SETREDRAW, FALSE, 0);
            entries::RefreshPropertyPane(frame + kPropertyPane, shown, 0);
            SendMessageW(list, WM_SETREDRAW, TRUE, 0);
            InvalidateRect(list, nullptr, TRUE);
        }
    }

    // 还没有创建出来的那种组件。
    std::uint32_t FirstWithoutLive() const {
        const FormRecords records(form_);
        for (std::uint32_t i = 0; i < records.count; ++i) {
            Item item;
            if (form_format::Parse(records.at(i), item) && !item.is_menu() && !item.live) {
                return item.type;
            }
        }
        return 0;
    }

    // 组件创建失败时，IDE 会投递一个命令，稍后弹出错误框。我们自己恢复和报告，所以把它取走，其他命令原样放回去。
    static void DropErrorBox() {
        constexpr WPARAM kShowError = 0x73;
        const HWND window = Field<HWND>(At<char*>(kMainFrame), kWindowHandle);
        std::vector<MSG> others;
        MSG message;
        while (PeekMessageA(&message, window, WM_COMMAND, WM_COMMAND, PM_REMOVE | PM_NOYIELD)) {
            if (message.wParam != kShowError) {
                others.push_back(message);
            }
        }
        for (const MSG& other : others) {
            PostMessageA(other.hwnd, other.message, other.wParam, other.lParam);
        }
    }

    void* const form_;
    const std::uint32_t form_id_;
    const ItemRecords items_;
    KeptUnits kept_;
    void* const designer_;
    std::vector<std::uint32_t> selected_;
    struct OldUnit {
        std::uint32_t id;
        HWND window;
        std::uint32_t type;
    };
    std::vector<OldUnit> doomed_;  // 最后要销毁的活动组件
    std::vector<std::uint32_t> recreated_;  // 只换了内容，单独重建就行的组件
    std::uint32_t failed_ = 0;
    bool items_changed_ = false;            // 组件有增减
    bool rebuild_ = false;
    bool menu_changed_ = false;
    bool moved_ = false;
};

// ---------------------------------------------------------------- 用户正在用设计器

// 设计器开着时，用户在拖动、框选，或者在属性表里打了字还没有确认，这时不能改。
bool UserIsDesigning() {
    if (GetCapture()) {
        return true;
    }
    const HWND focus = GetFocus();
    const HWND pane = Field<HWND>(At<char*>(kMainFrame) + kPropertyPane, kWindowHandle);
    if (!focus || !pane || !IsChild(pane, focus)) {
        return false;
    }
    wchar_t name[16]{};
    GetClassNameW(focus, name, static_cast<int>(std::size(name)));
    return _wcsicmp(name, L"Edit") == 0 && SendMessageW(focus, EM_GETMODIFY, 0, 0) != 0;
}

void CheckIdle(std::uint32_t form, const EditState& state) {
    if (GetEditState() != state) {
        throw Error(Reason::kChanged, "工程刚刚被改过，没有修改");
    }
    if (UserIsDesigning()) {
        throw Error(Reason::kBusy, "用户正在设计器里拖动组件，或者正在属性表里输入，没有修改。请过几秒再试");
    }
    bool broken = false;
    Protect("检查设计器", [&] {
        void* const object = form ? FormObject(form) : nullptr;
        broken = object && DesignerOf(object) && DesignerIsBroken(object);
    });
    if (broken) {
        throw Error(Reason::kUnsupported, "这个窗口的设计器里有组件没能显示出来，没有修改。请让用户关掉它的设计器再试");
    }
}

// ---------------------------------------------------------------- 改代码的部分

// 工程里提到 name 的全部页，改名时要核对。
std::vector<RenamePage> PagesWith(const std::string& name) {
    std::vector<RenamePage> found;
    const std::string wanted = Fold(name);
    for (const Page& page : ListPages()) {
        if (page.id.type == PageType::kForm || page.id.type == PageType::kPicture || page.id.type == PageType::kSound) {
            continue;
        }
        std::string text = ReadPage(page.id);
        if (Fold(text).find(wanted) != std::string::npos) {
            found.push_back({page.id, std::move(text)});
        }
    }
    return found;
}

// 编号是 sub 的子程序在它的程序集里排第几个。
struct SubPlace {
    std::uint32_t assembly = 0;
    int index = -1;
    std::string name;
};
SubPlace FindSubPlace(std::uint32_t sub) {
    SubPlace place;
    Protect("查找子程序", [&] {
        const void* const object = Table(Part(kSubs)).find(sub);
        const auto assembly_id = object ? Field<std::uint32_t>(object, 0x0C) : 0;
        const void* const assembly = assembly_id ? Table(Part(kAssemblies)).find(assembly_id) : nullptr;
        if (!assembly) {
            return;
        }
        const auto count = Field<std::uint32_t>(assembly, 0x3C) / 4;
        const auto* const ids = count ? Field<const std::uint32_t*>(assembly, 0x34) : nullptr;
        const auto* const found = std::find(ids, ids + count, sub);
        if (found != ids + count) {
            place = {assembly_id, static_cast<int>(found - ids), std::string(Text(object, 0))};
        }
    });
    if (place.index < 0) {
        throw Error(Reason::kChanged, "事件子程序已经变了，没有修改");
    }
    return place;
}

std::string WithoutReturns(std::string text) {
    std::erase(text, '\r');
    return text;
}

void RemoveSub(std::uint32_t sub) {
    const SubPlace place = FindSubPlace(sub);
    const PageId page{PageType::kCode, place.assembly};
    const std::string raw = ReadPage(page);
    const std::string old_text = WithoutReturns(GbkToUtf8(raw));
    const auto lines = code_text::Lines(old_text);
    std::string text;
    int index = -1;
    std::size_t first = lines.size();
    std::size_t next = lines.size();
    for (const code_text::Item& item : code_text::Items(old_text)) {
        if (item.is_sub && ++index == place.index) {
            first = static_cast<std::size_t>(item.first_line) - 1;
            next = static_cast<std::size_t>(item.last_line);
        }
    }
    const bool found = first < lines.size();
    // 声明后面和子程序之间的空行是 IDE 输出文本时另写的分隔，不是语句。要一起去掉，留下来就成了前一个子程序末尾的空行。
    const auto blank = [&](std::size_t i) { return lines[i].find_first_not_of(' ') == std::string_view::npos; };
    while (next < lines.size() && blank(next)) {
        ++next;
    }
    if (next == lines.size() && first > 0 && blank(first - 1)) {
        --first;  // 删的是最后一个，和前一个之间的分隔也不要了
    }
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (i < first || i >= next) {
            text.append(lines[i]).append("\n");
        }
    }
    PageChange change;
    const std::string problem = code_text::PlanChange(PageType::kCode, old_text, text, change);
    std::string bad;
    if (!found || !problem.empty() ||
        !WritePage(page, raw, change, Utf8ToGbk(text, bad).value_or(std::string())).matched) {
        throw Error(Reason::kFailed, "没能删掉空的事件子程序");
    }
}

// 新建事件子程序时，IDE 会把打开着的程序集页的光标移到新子程序上。这里记下位置，做完移回来。
class KeepCaret {
public:
    explicit KeepCaret(std::uint32_t assembly) {
        const void* const object = assembly ? Table(Part(kAssemblies)).find(assembly) : nullptr;
        for (int i = 0; object && i < At<int>(0x675B38); ++i) {
            void* const editor = At<void* const*>(0x675B34)[i];
            const auto& view = Field<entries::PageView>(editor, 0);
            if (view.type == static_cast<std::uint32_t>(PageType::kCode) && view.assembly == object) {
                editor_ = editor;
                std::memcpy(caret_, &Field<int>(editor, kCaret), sizeof(caret_));
                top_ = entries::GetScroll(editor, 1);
            }
        }
    }
    void Restore() const {
        if (!editor_) {
            return;
        }
        entries::ClearSelection(editor_, nullptr, 1, 0);
        entries::MoveCaret(editor_, caret_[0], caret_[1], 0, 1, 1);
        Field<int>(editor_, kCaret + 8) = caret_[2];
        Field<int>(editor_, kCaret + 12) = caret_[3];
        entries::FixCaret(editor_, nullptr);
        entries::ScrollToRow(editor_, top_);
    }

private:
    static constexpr std::size_t kCaret = 0x74;  // 行、列、行内选择的起点、光标字符位置
    void* editor_ = nullptr;
    int caret_[4]{};
    int top_ = 0;
};

// ---------------------------------------------------------------- 执行

class Writer {
public:
    explicit Writer(const FormChange& change) : change_(change), form_(change.form) {}

    FormChanged Run() {
        if (!form_) {
            Create();
        }
        for (const FormStep& step : change_.steps) {
            std::visit([this](const auto& each) { Do(each); }, step);
            Join();
        }
        CheckResult();
        return std::move(result_);
    }

private:
    // 每一步各自提交，再和前一步合成一步。
    void Join() {
        if (steps_++ > 0) {
            JoinLastSteps();
        }
    }

    // 只用来保证整个修改的开头是这个窗口的设计器，见 BeginFormStep。
    void Mark() {
        Guard("修改窗口", [&] {
            BeginFormStep(form_);
            CommitFormStep(form_);
        });
        Join();
    }

    void Create() {
        Guard("新建窗口", [&] {
            BeginOwnStep(nullptr);
            const int index = InsertForm(kHost, kProject, -1);
            const Table forms(Part(kForms));
            if (index >= 0 && static_cast<std::uint32_t>(index) < forms.count) {
                form_ = forms.ids[index];
                void* const form = forms.object(static_cast<std::uint32_t>(index));
                ids_[kNewWindow] = FormRecords(form).ids[0];
                SetItemText(form, form_, 0, String(change_.new_name).get(), 0);
            }
            entries::RefreshEditors(kHost, 0, nullptr, 0, 0);
            entries::MarkTreeChanged(kHost);
            CommitFormStep(form_);
        });
        if (!form_) {
            throw Error(Reason::kFailed, "IDE 没能新建窗口");
        }
        Join();
    }

    std::uint32_t RealId(std::uint32_t id) const {
        const auto found = ids_.find(id);
        return found == ids_.end() ? id : found->second;
    }

    // 把临时编号换成真正的编号。
    FormContent Real(const FormContent& content) {
        FormContent real = content;
        for (std::size_t i = 0; i < real.ids.size(); ++i) {
            std::uint32_t& id = real.ids[i];
            if (id >= kNewId && !ids_.contains(id)) {
                auto& counter = Field<std::uint32_t>(kProject, kIdCounter);
                counter = counter == 0xFFFFFF ? 0xFFFF : counter;
                Item item;
                form_format::Parse(real.records[i], item);
                ids_[id] = ++counter | (item.is_menu() ? 0x26000000 : 0x16000000);
            }
            id = RealId(id);
        }
        for (std::string& record : real.records) {
            Item item;
            form_format::Parse(record, item);
            if (item.is_menu()) {
                continue;
            }
            item.parent = RealId(item.parent);
            for (std::uint32_t& child : item.children) {
                child = RealId(child);
            }
            record = form_format::Build(item, record);
        }
        return real;
    }

    void Do(const ChangeContent& step) {
        const FormContent content = Real(step.content);
        RawRecords before;
        Guard("修改窗口", [&] { before = TakeRaw(FormObject(form_)); });
        std::uint32_t failed = 0;
        // 先回到这一步之前，前面已经提交的步骤才能正常撤销。
        const auto put_back = [&] {
            AbandonUndo(entries::kUndo);
            PutRaw(FormObject(form_), before);
        };
        try {
            Guard("修改窗口", [&] {
                BeginFormStep(form_);
                failed = ContentWriter(FormObject(form_), form_).Write(content);
                if (failed) {
                    put_back();
                    return;
                }
                CommitFormStep(form_);
            });
        } catch (const Crash&) {
            guard::Run(put_back);
            throw;
        }
        if (failed) {
            throw Error(Reason::kFailed, "设计器没能重建其中的组件。为了恢复，窗口的设计器已经关掉，可以直接再试一次");
        }
    }

    // event 为 true 时，改的是跟着组件或窗口一起改名的事件子程序。
    void Rename(const NameChange& change, bool event = false) {
        if (steps_ == 0) {
            Mark();
        }
        RenameRequest request{{change}, PagesWith(change.old_name), GetEditState(), false, false, /*shows_notes=*/true};
        RenameOutcome outcome = project::Rename(request);
        int count = 0;
        for (const int each : outcome.counts) {
            count += each;
        }
        result_.references.push_back(change.kind == NameKind::kSub ? std::max(count - 1, 0) : count);
        std::ranges::move(outcome.unclear, std::back_inserter(result_.unclear));
        if (event) {
            // 组件名和子程序名一起改，事件照常对应。改名过程中两者暂时对不上，这两种说明不成立。
            std::erase_if(outcome.notes, [](const std::string& note) {
                return note.ends_with("改名后事件不再触发它") || note.ends_with("可能会被事件触发");
            });
        }
        std::ranges::move(outcome.notes, std::back_inserter(result_.notes));
    }

    void Do(const RenameItem& step) {
        Rename({{PageType::kForm, form_}, step.id ? NameKind::kComponent : NameKind::kForm, 0, 0, step.old_name, step.new_name});
        // 设计器里显示着名称的地方：属性表上面的组件列表和标题栏。
        Guard("刷新设计器", [&] {
            char* const frame = At<char*>(kMainFrame);
            void* const shown = Field<void*>(frame, kCurrentDesigner);
            if (shown && shown == DesignerOf(FormObject(form_))) {
                entries::RefreshPropertyPane(frame + kPropertyPane, shown, 0);
            }
            RefreshTitles(kHost);
        });
    }

    void Do(const RenameSub& step) {
        const SubPlace place = FindSubPlace(step.sub);
        Rename({{PageType::kCode, place.assembly}, NameKind::kSub, place.index, 0, place.name, step.new_name}, step.event);
    }

    void Do(const DeleteSub& step) {
        if (steps_ == 0) {
            Mark();
        }
        RemoveSub(step.sub);
    }

    // 新的子程序可能和别处的同名，让以前写的调用换成它，这里和新建它记在同一步撤销里。
    void Do(const AddEventSub& step) {
        const ExactNames exact;
        BindResult bound;
        Guard("绑定事件", [&] {
            void* const form = FormObject(form_);
            entries::PageView view{};
            view.type = static_cast<std::uint32_t>(PageType::kForm);
            view.form = form;
            view.project = kProject;
            const KeepCaret caret(Field<std::uint32_t>(form, kFormAssembly));
            const std::uint32_t id = step.component == kNewWindow || step.component >= kNewId ? RealId(step.component) : step.component;
            const Table subs(Part(kSubs));
            const std::set<std::uint32_t> before(subs.ids, subs.ids + subs.count);
            BeginFormStep(form_);
            AddEvent(&view, id, step.event);
            BindRequest names;
            const Table now(Part(kSubs));
            std::ranges::copy_if(std::span(now.ids, now.count), std::back_inserter(names.added),
                                 [&](std::uint32_t each) { return !before.contains(each); });
            bound = BindNames(names);
            if (bound.checked > 0) {
                entries::RefreshEditors(kHost, 0, nullptr, 0, 0);
            }
            CommitFormStep(form_);
            caret.Restore();
        });
        if (!bound.ok) {
            throw Error(Reason::kFailed, "新建事件子程序以后，代码里的名称没能对应好");
        }
        std::ranges::move(bound.notes, std::back_inserter(result_.notes));
        added_events_.emplace_back(step.component, step.event);
    }

    // 重新读取，确认和要求的完全一样。
    void CheckResult() {
        result_.data = ReadForm({PageType::kForm, form_});
        const FormContent now = ContentOf(result_.data);
        bool matched = now == Real(change_.content) && result_.data.name == change_.name;
        for (const auto& [component, event] : added_events_) {
            matched = matched && std::ranges::any_of(result_.data.bindings, [&](const FormBinding& binding) {
                          return binding.component == RealId(component) && binding.event == event;
                      });
        }
        if (!matched) {
            throw Error(Reason::kFailed, "IDE 得到的结果和要求的不同");
        }
    }

    const FormChange& change_;
    std::uint32_t form_;
    std::map<std::uint32_t, std::uint32_t> ids_;  // 临时编号 → 真正的编号
    std::vector<std::pair<std::uint32_t, int>> added_events_;
    int steps_ = 0;
    FormChanged result_;
};

// 事件绑定，去掉名称，只比较对应关系。
std::set<std::tuple<std::uint32_t, int, std::uint32_t>> Links(const FormData& data) {
    std::set<std::tuple<std::uint32_t, int, std::uint32_t>> links;
    for (const FormBinding& binding : data.bindings) {
        links.emplace(binding.component, binding.event, binding.sub_id);
    }
    return links;
}

// 修改前的样子，用来恢复和核对。
struct Baseline {
    std::vector<std::uint32_t> forms;
    std::uint32_t assemblies = 0;
    std::uint32_t subs = 0;
    FormData data;   // 新建窗口时是空的
    RawRecords raw;
};

std::vector<std::uint32_t> FormIds() {
    const Table forms(Part(kForms));
    return {forms.ids, forms.ids + forms.count};
}

Baseline TakeBaseline(std::uint32_t form) {
    Baseline before;
    if (form) {
        before.data = ReadForm({PageType::kForm, form});
    }
    Protect("检查窗口", [&] {
        before.forms = FormIds();
        before.assemblies = Table(Part(kAssemblies)).count;
        before.subs = Table(Part(kSubs)).count;
        if (form) {
            before.raw = TakeRaw(FormObject(form));
        }
    });
    return before;
}

// 退回到开始之前，并确认完全恢复。撤销以后仍然不同时，把记录整块写回去。
bool RestoreTo(UndoPoint& point, std::uint32_t form, const Baseline& before) {
    bool same = false;
    const auto check = [&] {
        same = FormIds() == before.forms && Table(Part(kAssemblies)).count == before.assemblies &&
               Table(Part(kSubs)).count == before.subs;
        entries::RefreshEditors(kHost, 0, nullptr, 0, 0);
    };
    if (guard::Run([&] { point.Return(); }) != 0 || guard::Run(check) != 0 || !same || !form) {
        return same;
    }
    const auto matches = [&] {
        try {
            const FormData now = ReadForm({PageType::kForm, form});
            return ContentOf(now) == ContentOf(before.data) && now.name == before.data.name &&
                   now.assembly_id == before.data.assembly_id && Links(now) == Links(before.data);
        } catch (const Error&) {
            return false;
        }
    };
    return matches() || (guard::Run([&] { PutRaw(FormObject(form), before.raw); }) == 0 && matches());
}

// 已经恢复原状时，IDE 自己报告的错误（例如内存不足）不影响以后继续用；访问内存出错则说明数据和预期不同，仍然停用。
[[noreturn]] void ReportCrash(const Crash& crash, bool restored) {
    try {
        Fail(crash.action, crash.code, !restored);
    } catch (const Error& error) {
        throw Error(error.reason, std::string(error.what()) + (restored ? "。窗口已经恢复原状，没有修改"
                                                                        : "。没能恢复原来的内容，请让用户检查这个窗口，必要时用备份恢复"));
    }
}

}  // namespace

FormChanged WriteForm(const FormChange& change) {
    CheckWritable();
    CheckEntries();
    CheckIdle(change.form, change.state);
    WatchUndo();
    std::size_t size = 0;
    for (const std::string& record : change.content.records) {
        size += record.size();
    }
    if (size > kLargestContent) {
        throw Error(Reason::kUnsupported, "窗口的内容超过 64 MB，没有修改。请换小一点的图片");
    }
    UndoPoint point;
    const Baseline before = TakeBaseline(change.form);
    try {
        return Writer(change).Run();
    } catch (const Crash& crash) {
        ReportCrash(crash, RestoreTo(point, change.form, before));
    } catch (const Error& error) {
        const bool restored = RestoreTo(point, change.form, before);
        if (error.reason == Reason::kDisabled || !restored) {
            throw Error(error.reason == Reason::kDisabled ? Reason::kDisabled : Reason::kFailed,
                        std::string(error.what()) + (restored ? "。窗口已经恢复原状" : "。没能恢复原来的内容，请让用户检查这个窗口，必要时用备份恢复"));
        }
        throw Error(error.reason == Reason::kChanged ? Reason::kFailed : error.reason,
                    std::string(error.what()) + "。已经恢复原状，没有修改");
    }
}

void RemoveForm(std::uint32_t form, const EditState& state) {
    CheckWritable();
    CheckEntries();
    CheckIdle(form, state);
    UndoPoint point;
    const int position = At<int>(kUndoPosition);
    const Baseline before = TakeBaseline(form);
    bool removed = false;
    // 窗口还在，撤销记录里却已经有了“删除窗口”：照着撤销会再插回一份。这时只丢掉记录，把程序集重新对应到窗口。
    const auto restore = [&] {
        guard::Run([&] {
            if (!FormObject(form)) {
                return;
            }
            if (At<int>(kUndoTransaction) != -1) {
                AbandonUndo(entries::kUndo);
            }
            At<int>(kUndoPosition) = position;
            if (void* const assembly = before.data.assembly_id ? Table(Part(kAssemblies)).find(before.data.assembly_id) : nullptr) {
                Field<std::uint32_t>(assembly, kAssemblyForm) = form;
            }
            RefreshTitles(kHost);
        });
        return RestoreTo(point, form, before);
    };
    try {
        Guard("删除窗口", [&] {
            BeginFormStep(form);
            CloseEditors(kHost, static_cast<int>(PageType::kForm), FormObject(form));
            RecordRemoval(kHost, kProject, PageType::kForm, form);
            DeleteFormObject(Part(kForms), form, 1);
            entries::RefreshEditors(kHost, 0, nullptr, 0, 0);
            entries::MarkTreeChanged(kHost);
            RefreshTitles(kHost);
            entries::CommitUndo(entries::kUndo, nullptr);
            std::vector<std::uint32_t> wanted = before.forms;
            std::erase(wanted, form);
            removed = FormIds() == wanted;
        });
    } catch (const Crash& crash) {
        ReportCrash(crash, restore());
    }
    if (!removed) {
        const bool restored = restore();
        throw Error(Reason::kFailed, restored ? "IDE 没能删除这个窗口，已经恢复原状"
                                              : "删除的结果不对，而且没能恢复。请让用户检查程序树，必要时用备份恢复");
    }
}

FormSize DefaultFormSize() {
    CheckAccess();
    bool allowed = false;
    Protect("检查工程类型", [&] { allowed = FormsAllowed(kProject) != 0; });
    if (!allowed) {
        throw Error(Reason::kUnsupported, "这种工程不能有窗口，没有新建。要窗口程序才行");
    }
    return {At<int>(kDefaultFormWidth), At<int>(kDefaultFormHeight)};
}

std::vector<SubInfo> ListFormSubs(std::uint32_t assembly) {
    CheckAccess();
    std::vector<SubInfo> subs;
    Protect("读取窗口程序集", [&] {
        const void* const object = assembly ? Table(Part(kAssemblies)).find(assembly) : nullptr;
        const auto count = object ? Field<std::uint32_t>(object, 0x3C) / 4 : 0;
        SubFinder find;
        for (std::uint32_t i = 0; i < count; ++i) {
            const std::uint32_t id = Field<const std::uint32_t*>(object, 0x34)[i];
            const void* const sub = find(id);
            if (!sub) {
                continue;
            }
            // 局部变量也算有内容。每条空语句是 1 个字节以外全是 0 的固定格式，所以看文字最可靠。
            bool empty = RecordCount(&Field<std::byte>(sub, 0x18)) == 0;
            const auto statements = Field<std::uint32_t>(sub, 0x68) / 4;
            for (std::uint32_t k = 0; empty && k < statements; ++k) {
                const char* text = nullptr;
                entries::InitString(&text, "");
                entries::GetStatementText(const_cast<void*>(sub), Field<const int*>(sub, 0x60)[k], &text);
                empty = std::string_view(text).find_first_not_of(" \r\n") == std::string_view::npos;
                entries::FreeString(&text);
            }
            subs.push_back({id, std::string(Text(sub, 0)), empty});
        }
    });
    return subs;
}

bool IsValidName(const std::string& gbk) {
    CheckAccess();
    bool valid = false;
    Protect("检查名称", [&] { valid = entries::IsValidName(gbk.c_str(), nullptr, 0, 0, 0, 0) != 0; });
    return valid;
}

}  // namespace project
