#include "ide/page_writer.h"

#include <windows.h>
#include <imm.h>

#include <algorithm>
#include <optional>
#include <vector>

#include "ide/access.h"
#include "ide/code_text.h"
#include "ide/entries.h"
#include "text.h"

namespace project {

using namespace access;
using Reason = Error::Reason;

namespace {

// 编辑器对象里的偏移。前 0x60 字节和 entries::PageView 相同。
constexpr std::size_t kEditorWindow = 0x1C;
constexpr std::size_t kCaretRow = 0x74;
constexpr std::size_t kCaretColumn = 0x78;
constexpr std::size_t kSelectStart = 0x7C;    // 行内选择的起点
constexpr std::size_t kCaretPosition = 0x80;  // 光标在行内的字符位置
constexpr std::size_t kSelectionBytes = 0xC8;  // 选中的行的数据长度，0 表示没有选中整行

constexpr std::uintptr_t kCurrentEditor = 0x675B44;  // 用户正在用的编辑器

// 调用对象的虚函数，slot 是虚表里的字节偏移。
template <class Result, class... Arguments>
Result Virtual(void* object, std::size_t slot, Arguments... arguments) {
    void* const function = Field<void*>(Field<void*>(object, 0), slot);
    return reinterpret_cast<Result(__thiscall*)(void*, Arguments...)>(function)(object, arguments...);
}

int RowCount(void* editor) {
    return entries::GetRowCount(static_cast<entries::PageView*>(editor));
}

// ---------------------------------------------------------------- 解析文本

enum class Kind { kVar, kSub, kDataType, kDllCommand, kGlobalVar };

class Package {
public:
    Package() { entries::InitPackage(&package_); }
    ~Package() { entries::FreePackage(&package_); }
    Package(const Package&) = delete;
    Package& operator=(const Package&) = delete;

    // 解析 text，并确认里面正好是 count 个 kind，没有别的东西。返回空表示成功，否则是原因。
    std::string Parse(const std::string& text, Kind kind, int count);
    entries::Package* get() { return &package_; }

private:
    void CollectVars();
    int Unshield(const char* placeholder);
    std::string CheckContent(Kind kind, int count);

    entries::Package package_;
};

// 解析器会把全角空格拆成两个半角空格，字符串里的也不例外。
// 所以先换成文本里没有出现过的一个自定义字符，解析完再换回来。返回换了几处。
int Shield(std::string& text, char (&placeholder)[2]) {
    std::vector<std::size_t> positions;
    for (std::size_t i = 0; i + 1 < text.size(); ++i) {
        if (text[i] & 0x80) {
            if (text[i] == '\xA1' && text[i + 1] == '\xA1') {
                positions.push_back(i);
            }
            ++i;
        }
    }
    if (positions.empty()) {
        return 0;
    }
    for (int lead = 0xFE; lead >= 0xF8; --lead) {
        for (int trail = 0xFE; trail >= 0xA1; --trail) {
            placeholder[0] = static_cast<char>(lead);
            placeholder[1] = static_cast<char>(trail);
            if (text.find(placeholder, 0, 2) == std::string::npos) {
                for (const std::size_t position : positions) {
                    text.replace(position, 2, placeholder, 2);
                }
                return static_cast<int>(positions.size());
            }
        }
    }
    return -1;
}

int ReplaceIn(char* data, std::size_t size, const char* placeholder) {
    int count = 0;
    for (std::size_t i = 0; i + 1 < size; ++i) {
        if (data[i] == placeholder[0] && data[i + 1] == placeholder[1]) {
            data[i] = data[i + 1] = '\xA1';
            ++count;
            ++i;
        }
    }
    return count;
}

int ReplaceInText(void* object, std::size_t offset, const char* placeholder) {
    const std::string_view text = Text(object, offset);
    return ReplaceIn(const_cast<char*>(text.data()), text.size(), placeholder);
}

int ReplaceInBuffer(void* object, std::size_t offset, const char* placeholder) {
    auto& buffer = Field<entries::Buffer>(object, offset);
    return buffer.length ? ReplaceIn(buffer.data, buffer.length, placeholder) : 0;
}

constexpr std::size_t kRecordData = 0x08;  // 记录集合里的缓冲区

// 在解析出的所有文本里把占位字符换回全角空格，返回换了几处。
int Package::Unshield(const char* placeholder) {
    int count = ReplaceInBuffer(&package_, kGlobalVars + kRecordData, placeholder);
    const Table subs(&Field<std::byte>(&package_, kSubs));
    for (std::uint32_t i = 0; i < subs.count; ++i) {
        void* sub = subs.object(i);
        count += ReplaceInText(sub, 0x08, placeholder);                  // 备注
        count += ReplaceInBuffer(sub, 0x18 + kRecordData, placeholder);  // 局部变量
        count += ReplaceInBuffer(sub, 0x38 + kRecordData, placeholder);  // 参数
        count += ReplaceInBuffer(sub, 0xBC, placeholder);                // 代码
    }
    const Table types(&Field<std::byte>(&package_, kDataTypes));
    for (std::uint32_t i = 0; i < types.count; ++i) {
        count += ReplaceInText(types.object(i), 0x04, placeholder);
        count += ReplaceInBuffer(types.object(i), 0x0C + kRecordData, placeholder);
    }
    const Table commands(&Field<std::byte>(&package_, kDllCommands));
    for (std::uint32_t i = 0; i < commands.count; ++i) {
        count += ReplaceInText(commands.object(i), 0x04, placeholder);
        count += ReplaceInText(commands.object(i), 0x30, placeholder);  // 库文件名
        count += ReplaceInText(commands.object(i), 0x34, placeholder);  // 库中命令名
        count += ReplaceInBuffer(commands.object(i), 0x10 + kRecordData, placeholder);
    }
    return count;
}

// 没有归属的变量先被放进一个没有名字的语句块。照 IDE 粘贴时的做法，把它们收集到包的变量表里。
void Package::CollectVars() {
    void* const blocks = &Field<std::byte>(&package_, kLooseBlocks);
    void* const vars = &Field<std::byte>(&package_, kGlobalVars);
    for (int i = Field<int>(blocks, 8) - 1; i >= 0; --i) {
        void* block = Field<void**>(blocks, 4)[i];
        for (const std::size_t offset : {0x38, 0x18}) {  // 参数、局部变量
            void* records = &Field<std::byte>(block, offset);
            entries::AppendRecords(vars, records, 0, RecordCount(records));
        }
        if (Field<int>(block, 0xCC) == 0) {  // 没有代码
            entries::DestroySub(block);
            entries::Delete(block);
            entries::RemoveFromArray(blocks, i, 1);
        }
    }
}

std::string Package::CheckContent(Kind kind, int count) {
    const auto objects = [this](std::size_t offset) { return static_cast<int>(Field<std::uint32_t>(&package_, offset + 0x18) / 8); };
    const bool is_var = kind == Kind::kVar || kind == Kind::kGlobalVar;
    const struct {
        const char* name;
        int actual;
        int expected;
    } parts[] = {
        {"没有归属的语句", Field<int>(&package_, kLooseBlocks + 8), 0},
        {"支持库引用", Field<int>(&package_, kLibraries + 8), 0},
        {"变量", RecordCount(&Field<std::byte>(&package_, kGlobalVars)), is_var ? count : 0},
        {"子程序", objects(kSubs), kind == Kind::kSub ? count : 0},
        {"数据类型", objects(kDataTypes), kind == Kind::kDataType ? count : 0},
        {"DLL 命令", objects(kDllCommands), kind == Kind::kDllCommand ? count : 0},
        {"程序集", objects(kAssemblies), 0},
        {"窗口", objects(kForms), 0},
        {"常量或资源", RecordCount(&Field<std::byte>(&package_, kConstants)), 0},
    };
    for (const auto& part : parts) {
        if (part.actual != part.expected) {
            return "IDE 解析出 " + std::to_string(part.actual) + " 个" + part.name + "，应该是 " +
                   std::to_string(part.expected) + " 个。请检查声明行的写法";
        }
    }
    if (!is_var) {
        const std::size_t offset = kind == Kind::kSub ? kSubs : kind == Kind::kDataType ? kDataTypes : kDllCommands;
        const Table table(&Field<std::byte>(&package_, offset));
        for (std::uint32_t i = 0; i < table.count; ++i) {
            if (Text(table.object(i), 0).empty()) {
                return "第 " + std::to_string(i + 1) + " 个要写入的声明名称不合法";
            }
        }
    }
    return {};
}

std::string Package::Parse(const std::string& text, Kind kind, int count) {
    std::string source = ToGbk(L".版本 2\r\n") + text;
    char placeholder[2];
    const int shielded = Shield(source, placeholder);
    if (shielded < 0) {
        return "无法保留文本里的全角空格";
    }
    entries::Buffer buffer;
    entries::InitBuffer(&buffer);
    const bool parsed = entries::AppendBuffer(&buffer, source.c_str(), static_cast<int>(source.size()) + 1) &&
                        entries::ParseText(&package_, &buffer);
    entries::FreeBuffer(&buffer);
    if (!parsed) {
        return "IDE 不能解析文本，可能是内存不足";
    }
    CollectVars();
    if (shielded > 0 && Unshield(placeholder) != shielded) {
        return "无法保留文本里的全角空格，请改用半角空格";
    }
    return CheckContent(kind, count);
}

// ---------------------------------------------------------------- 编辑器

// 一页的编辑器。已经打开的直接用；没打开的建一个不显示的，用完销毁。
class Editor {
public:
    explicit Editor(PageId id);
    ~Editor() {
        if (frame_) {
            Virtual<int>(frame_, 0x58);  // DestroyWindow，文档和视图随之释放
        }
    }
    Editor(const Editor&) = delete;
    Editor& operator=(const Editor&) = delete;

    void* get() const { return editor_; }  // 创建失败时为空
    bool hidden() const { return frame_ != nullptr; }

private:
    void CreateHidden(PageId id, void* object);

    void* editor_ = nullptr;
    void* frame_ = nullptr;
};

Editor::Editor(PageId id) {
    void* const assembly = id.type == PageType::kCode ? Table(Part(kAssemblies)).find(id.object) : nullptr;
    void** const editors = At<void**>(0x675B34);
    for (int i = 0; i < At<int>(0x675B38); ++i) {
        const auto& view = Field<entries::PageView>(editors[i], 0);
        if (view.type == static_cast<std::uint32_t>(id.type) && (!assembly || view.assembly == assembly)) {
            editor_ = editors[i];
            return;
        }
    }
    CreateHidden(id, assembly);
}

// 照 IDE 创建页的函数 0x403190 的步骤做，只有最后一步不同：告诉框架不要显示，也就不会激活。
void Editor::CreateHidden(PageId id, void* assembly) {
    void* const document_template = At<void*>(0x676030);
    void* const document = Virtual<void*>(document_template, 0x6C);  // CreateNewDocument
    if (!document) {
        return;
    }
    Field<PageType>(document, 0x50) = id.type;
    switch (id.type) {
        case PageType::kCode:
            Field<void*>(document, 0x68) = assembly;
            Field<int>(document, 0x6C) = 0;
            break;
        case PageType::kDataType: Field<void*>(document, 0x54) = Part(kDataTypes); break;
        case PageType::kGlobalVar: Field<void*>(document, 0x58) = Part(kGlobalVars); break;
        case PageType::kDllCommand: Field<void*>(document, 0x5C) = Part(kDllCommands); break;
        default: break;
    }
    int& auto_delete = Field<int>(document, 0x48);
    const int saved = std::exchange(auto_delete, 0);
    void* const frame = Virtual<void*>(document_template, 0x70, document, static_cast<void*>(nullptr));  // CreateNewFrame
    auto_delete = saved;
    if (!frame) {
        Virtual<void*>(document, 0x04, 1);  // 析构并释放
        return;
    }
    frame_ = frame;
    entries::SetPageTitle(kHost, document);
    if (!Virtual<int>(document, 0x70)) {  // OnNewDocument
        return;
    }
    Virtual<void>(document_template, 0x74, frame, document, 0);  // InitialUpdateFrame，不显示
    if (void* position = Virtual<void*>(document, 0x60)) {       // GetFirstViewPosition
        void* const view = Virtual<void*>(document, 0x64, &position);  // GetNextView
        editor_ = Field<void*>(view, 0x40);
    }
}

class ViewState {
public:
    explicit ViewState(void* editor) {
        entries::InitBuffer(&buffer_);
        Virtual<void>(editor, 0xD0, &buffer_);
    }
    ~ViewState() { entries::FreeBuffer(&buffer_); }
    ViewState(const ViewState&) = delete;
    ViewState& operator=(const ViewState&) = delete;
    entries::Buffer* get() { return &buffer_; }

private:
    entries::Buffer buffer_;
};

HWND WindowOf(const void* editor) {
    return editor ? Field<HWND>(editor, kEditorWindow) : nullptr;
}

// 修改期间不重画正在显示的页，最后只画一次。IDE 每一步都会让所有打开的页重画，既慢又闪。
// 插入点是整个线程共用的，修改别的页会带动用户正在编辑的那一页，也要放回原处。
class PauseDrawing {
public:
    explicit PauseDrawing(const void* editor)
        : editor_(editor), windows_{WindowOf(editor), WindowOf(At<void*>(kCurrentEditor))} {
        GetCaretPos(&caret_);
        for (HWND& window : windows_) {
            if (window && IsWindowVisible(window)) {  // 两个相同时，第二个这时已经不可见
                SendMessageW(window, WM_SETREDRAW, FALSE, 0);
            } else {
                window = nullptr;
            }
        }
    }
    ~PauseDrawing() {
        for (const HWND window : windows_) {
            if (window) {
                SendMessageW(window, WM_SETREDRAW, TRUE, 0);
                InvalidateRect(window, nullptr, FALSE);
            }
        }
        if (At<void*>(kCurrentEditor) != editor_) {
            SetCaretPos(caret_.x, caret_.y);
        }
    }
    PauseDrawing(const PauseDrawing&) = delete;
    PauseDrawing& operator=(const PauseDrawing&) = delete;

private:
    const void* const editor_;
    HWND windows_[2];
    POINT caret_{};
};

// 打开着的页的光标和滚动位置，修改后按行数变化移到对应的位置。
class Position {
public:
    explicit Position(void* editor)
        : editor_(editor),
          row_(Field<int>(editor, kCaretRow)),
          column_(Field<int>(editor, kCaretColumn)),
          select_start_(Field<int>(editor, kSelectStart)),
          position_(Field<int>(editor, kCaretPosition)),
          top_(entries::GetScroll(editor, 1)) {}

    // 从第 first 行起的 removed 行换成了 added 行。
    void Shift(int first, int removed, int added) {
        for (int* row : {&row_, &top_}) {
            if (*row >= first + removed) {
                *row += added - removed;
            } else if (*row >= first) {
                *row = std::min(*row, first + std::max(added - 1, 0));
            }
        }
    }

    void Restore() const {
        entries::MoveCaret(editor_, row_, column_, 0, 1, 1);
        Field<int>(editor_, kSelectStart) = select_start_;
        Field<int>(editor_, kCaretPosition) = position_;
        entries::FixCaret(editor_, nullptr);
        entries::ScrollToRow(editor_, top_);
    }

private:
    void* const editor_;
    int row_;
    int column_;
    int select_start_;
    int position_;
    int top_;
};

// ---------------------------------------------------------------- 声明占的行

// 页里的一个声明。没有名字的变量、数据类型和 DLL 命令也占行，但 IDE 输出文本时会跳过它们。
struct Slot {
    int row;
    int rows;
    bool printed;
    bool folded;  // 子程序被用户折叠进一组，整组的行都算在第一个上
    const void* sub;  // 子程序对象，其他声明为空
};
using Slots = std::vector<Slot>;

constexpr int kTableHead = 3;  // 有内容的表格前面多出的行：标题、内容、下一级标题
constexpr int kEmptyTableHead = 2;

void Add(Slots& slots, int& row, int rows, bool printed, bool folded = false, const void* sub = nullptr) {
    slots.push_back({row, rows, printed, folded, sub});
    row += rows;
}

// 记录集合里的变量，每个占一行。
void AddVars(Slots& slots, int& row, void* records, bool skip_hidden) {
    const int count = RecordCount(records);
    const auto* data = count ? Field<const std::uint32_t*>(records, 0x10) : nullptr;
    for (int i = 0; i < count; ++i) {
        if (skip_hidden && Virtual<int>(records, 0x1C, i)) {
            continue;
        }
        const void* record = reinterpret_cast<const std::byte*>(data + 2 * count) + data[count + i] + 4;
        const char* name = Virtual<const char*>(records, 0x14, record);
        Add(slots, row, 1, *name != '\0');
    }
}

int VarRows(const void* records, int head) {
    const int count = RecordCount(records);
    return count > 0 ? count + head : 0;
}

// 子程序里语句的条数，每条占一行。
int CodeRows(const void* sub) {
    return static_cast<int>(Field<std::uint32_t>(sub, 0x68) / 4);
}

void* AssemblyOf(void* editor) {
    return const_cast<void*>(Field<entries::PageView>(editor, 0).assembly);
}

// 程序集变量，只有代码页有。
Slots VarSlots(PageId id, void* editor) {
    Slots slots;
    if (id.type == PageType::kCode) {
        int row = kTableHead;
        AddVars(slots, row, &Field<std::byte>(AssemblyOf(editor), 0x0C), false);
    }
    return slots;
}

// 子程序、数据类型、DLL 命令或全局变量。
Slots BlockSlots(PageId id, void* editor) {
    Slots slots;
    int row = 0;
    if (id.type == PageType::kCode) {
        const void* assembly = AssemblyOf(editor);
        row = std::max(VarRows(&Field<std::byte>(assembly, 0x0C), kTableHead), kEmptyTableHead);
        const Table subs(Part(kSubs));
        const auto count = Field<std::uint32_t>(assembly, 0x3C) / 4;
        const auto* ids = count ? Field<const std::uint32_t*>(assembly, 0x34) : nullptr;
        int depth = 0;
        for (std::uint32_t i = 0; i < count; ++i) {
            const void* sub = subs.find(ids[i]);
            const auto flags = Field<std::uint32_t>(sub, 0x10);
            const bool group_start = flags & 0x10;
            const bool group_end = flags & 0x20;
            if (depth > 0 || group_start) {
                Add(slots, row, depth == 0 ? 2 : 0, true, true, sub);
                depth += (group_start ? 1 : 0) - (group_end ? 1 : 0);
                continue;
            }
            Add(slots, row,
                std::max(VarRows(&Field<std::byte>(sub, 0x38), kTableHead), kEmptyTableHead) +
                    VarRows(&Field<std::byte>(sub, 0x18), 1) + CodeRows(sub),
                true, false, sub);
        }
    } else if (id.type == PageType::kGlobalVar) {
        row = 1;
        AddVars(slots, row, Part(kGlobalVars), true);
    } else {
        const bool is_type = id.type == PageType::kDataType;
        const Table table(Part(is_type ? kDataTypes : kDllCommands));
        for (std::uint32_t i = 0; i < table.count; ++i) {
            const void* object = table.object(i);
            if (Field<std::uint32_t>(object, 8) & (is_type ? 2 : 4)) {
                continue;  // 隐藏的不占行
            }
            Add(slots, row,
                is_type ? RecordCount(&Field<std::byte>(object, 0x0C)) + 3
                        : RecordCount(&Field<std::byte>(object, 0x10)) + 7,
                !Text(object, 0).empty());
        }
    }
    return slots;
}

int EndRow(const Slots& slots, int empty) {
    return slots.empty() ? empty : slots.back().row + slots.back().rows;
}

// 要换掉的槽位 [begin, end)。begin == end 表示只在 begin 前面插入。
struct Range {
    int begin;
    int end;
};

// 把“文本里的第几个声明”换算成槽位。个数和 count 对不上时返回空。
std::optional<Range> Locate(const Slots& slots, const BlockChange& change, int count) {
    std::vector<int> printed;
    for (int i = 0; i < static_cast<int>(slots.size()); ++i) {
        if (slots[i].printed) {
            printed.push_back(i);
        }
    }
    if (static_cast<int>(printed.size()) != count || change.first < 0 || change.removed < 0 ||
        change.first + change.removed > count) {
        return std::nullopt;
    }
    if (change.removed > 0) {
        return Range{printed[change.first], printed[change.first + change.removed - 1] + 1};
    }
    const int at = change.first == 0 ? 0 : printed[change.first - 1] + 1;
    return Range{at, at};
}

// ---------------------------------------------------------------- 修改

void DeleteRows(void* editor, int first, int end) {
    entries::SelectRows(editor, first, end - 1);
    entries::ReplaceSelection(editor, nullptr, 0, 0, 0);
}

void DeleteSlots(void* editor, const Slots& slots, Range range) {
    if (range.end > range.begin) {
        const Slot& last = slots[range.end - 1];
        DeleteRows(editor, slots[range.begin].row, last.row + last.rows);
    }
}

void InsertAt(void* editor, int row, bool after, Package& package) {
    entries::MoveCaret(editor, row, 0, 0, 1, 0);
    entries::ReplaceSelection(editor, package.get(), after ? 1 : 0, 0, 1);
}

// 换掉表格里的几个变量。head 是第一个变量所在的行。
void ChangeVars(void* editor, const Slots& slots, Range range, int head, bool insert, Package& package) {
    DeleteSlots(editor, slots, range);
    if (insert) {
        // 插在光标所在的变量前面；要加到最后时插在最后一个变量后面；一个都没有时光标放在表头。
        const int left = static_cast<int>(slots.size()) - (range.end - range.begin);
        const bool at_end = range.begin >= left;
        InsertAt(editor, left == 0 ? 0 : head + (at_end ? left - 1 : range.begin), at_end && left > 0, package);
    }
}

void ChangeSubs(void* editor, const Slots& slots, Range range, bool insert, Package& package) {
    DeleteSlots(editor, slots, range);
    if (insert) {
        // 新子程序总是插在光标所在的子程序后面；光标在表头时插在最前面。
        InsertAt(editor, range.begin == 0 ? 0 : slots[range.begin - 1].row, false, package);
    }
}

// 屏蔽刚写入的流程语句。屏蔽标志只对检查过的语句有效，所以要先检查。
void MaskFlows(PageId id, void* editor, int first_slot, const BlockChange& change) {
    if (change.masked.empty()) {
        return;
    }
    const Slots slots = BlockSlots(id, editor);
    std::vector<int> flows;  // 流程语句所在的行
    for (int i = first_slot; i < std::min(first_slot + change.added, static_cast<int>(slots.size())); ++i) {
        const Slot& slot = slots[i];
        const int count = CodeRows(slot.sub);
        if (count == 0) {
            continue;
        }
        const auto* offsets = Field<const std::uint32_t*>(slot.sub, 0x60);
        const auto* code = Field<const unsigned char*>(slot.sub, 0xC4);
        for (int k = 0; k < count; ++k) {
            const int tag = code[offsets[k]];
            if (tag == 0x6B || tag == 0x6C || tag == 0x6E || tag == 0x70 || tag == 0x71) {  // 如果、如果真、判断、循环首、循环尾
                flows.push_back(slot.row + slot.rows - count + k);
            }
        }
    }
    for (const int index : change.masked) {
        if (index < static_cast<int>(flows.size())) {
            entries::CheckStatement(editor, flows[index], 0, 0, 1);
            entries::ClearSelection(editor, nullptr, 1, 0);
            entries::SelectRows(editor, flows[index], flows[index]);
            entries::MaskStatements(editor, 1);
        }
    }
}

// 数据类型和 DLL 命令：插入点就是选中的第一项，选中的会被删掉。
void ChangeObjects(PageId id, void* editor, Slots slots, Range range, bool insert, Package& package) {
    if (slots.empty()) {
        // 空表里没有可选的行，IDE 会什么都不做。先建一个空项再换掉它。
        (id.type == PageType::kDataType ? entries::InsertDataType : entries::InsertDllCommand)(editor);
        slots = BlockSlots(id, editor);
        range = {0, 0};
    }
    if (range.end == range.begin) {
        ++range.end;  // 只有全是没名字的空项时才会这样，换掉一个空项
    }
    const Slot& last = slots[range.end - 1];
    entries::SelectRows(editor, slots[range.begin].row, last.row + last.rows - 1);
    entries::ReplaceSelection(editor, insert ? package.get() : nullptr, 0, 0, insert ? 1 : 0);
}

// 被折叠成一组的子程序不能只动其中一部分。
std::string CheckFolded(const Slots& slots, Range range) {
    const auto folded = [&](int i) { return i >= 0 && i < static_cast<int>(slots.size()) && slots[i].folded; };
    for (int i = range.begin; i < range.end; ++i) {
        if (folded(i)) {
            return "要修改的子程序在 IDE 里被折叠成了一组，请让用户先展开";
        }
    }
    return folded(range.begin - 1) && folded(range.end) ? "不能在 IDE 里折叠成一组的子程序中间插入，请让用户先展开"
                                                        : std::string();
}

int UndoPosition() {
    return At<int>(kUndoPosition);
}

// ---------------------------------------------------------------- 用户正在打字

// IDE 没有单独的行内编辑框，用户打的每个字立即成为工程的内容，各自提交。所以没有“还没写进工程的内容”会丢，
// 要防的只是把他此刻正在打字的那个声明换掉。

std::string View(void* editor) {
    ViewState view(editor);
    return {view.get()->data, view.get()->length};
}

int g_own_undo_position = -1;  // ELinker 最近一次写入提交后的位置
std::string g_typing_view;     // ELinker 写入时用户正在打字，这是写入后他的视图状态

// 最后一次修改是在光标所在的这一格里做的，而且光标还停在改完的位置。离开这一行、按回车、粘贴几行都不算。
//
// 撤销记录由一条条记录组成：2 字节类型、4 字节长度、内容。每一步以类型 1 开头、类型 2 结尾，内容是当时的视图状态：
// 页、行、列，然后是 4 字节的选择起点和 4 字节的光标位置，再后面是选中的行。
bool IsWhereLastEdited(void* editor, const std::string& view) {
    constexpr std::size_t kHead = 6;
    constexpr std::size_t kPosition = 8;
    if (Field<std::uint32_t>(editor, kSelectionBytes) != 0 || view.size() < kPosition) {
        return false;
    }
    const auto& log = Field<entries::Buffer>(entries::kUndo, 0x0C);
    const std::size_t end = std::min<std::size_t>(static_cast<std::size_t>(std::max(UndoPosition(), 0)), log.length);
    std::string_view begun;
    std::string_view ended;
    for (std::size_t at = 0; at + kHead <= end;) {
        const char* const record = log.data + at;
        const std::uint32_t size = Field<std::uint32_t>(record, 2);
        if (size > end - at - kHead) {
            return false;
        }
        const int type = Field<std::uint16_t>(record, 0);
        if (type == 1 || type == 2) {
            (type == 1 ? begun : ended) = {record + kHead, size};
        }
        at += kHead + size;
    }
    const std::string_view cell = std::string_view(view).substr(0, view.size() - kPosition);
    return ended == view && begun.starts_with(cell);
}

// 用户是不是正在 editor 里打字。切换到别的程序以后不算，否则他改完一行就让 AI 接着改时会一直被拒绝。
bool IsTyping(void* editor) {
    const HWND window = WindowOf(editor);
    if (!window || GetFocus() != window) {
        return false;
    }
    if (const HIMC context = ImmGetContext(window)) {
        const LONG composing = ImmGetCompositionStringW(context, GCS_COMPSTR, nullptr, 0);
        ImmReleaseContext(window, context);
        if (composing > 0) {
            return true;  // 输入法里有还没上屏的字
        }
    }
    const std::string view = View(editor);
    return view == g_typing_view || (UndoPosition() != g_own_undo_position && IsWhereLastEdited(editor, view));
}

bool Overlaps(const Slots& slots, Range range, int row) {
    return range.end > range.begin && row >= slots[range.begin].row &&
           row < slots[range.end - 1].row + slots[range.end - 1].rows;
}

// 撤销到 position，也就是写入之前，并去掉留下的“重做”。正常只有一步，但不能依赖这一点。
void Revert(int position) {
    for (int steps = 0; UndoPosition() > position && steps < 1000; ++steps) {
        const int before = UndoPosition();
        entries::StepUndo(kHost, 1, 1);
        if (UndoPosition() >= before) {
            break;
        }
    }
    Field<entries::Buffer>(entries::kUndo, 0x0C).length = static_cast<std::uint32_t>(UndoPosition());
}

}  // namespace

WriteResult WritePage(PageId id, const std::string& expected, const PageChange& change, const std::string& wanted) {
    CheckWritable();
    WriteResult result{false, {}};
    std::string problem;
    Reason reason = Reason::kUnsupported;
    bool touched = false;
    const DWORD code = guard::Run([&] {
        // 到 touched 为止都不会改动工程。
        if (!FormatPage(id, result.text)) {
            reason = Reason::kNotFound;
            problem = "找不到这一页，它可能已经被删除，请重新列出页";
            return;
        }
        if (result.text != expected) {
            reason = Reason::kChanged;
            problem = "这一页的内容已经变了，请重新读取后再修改";
            return;
        }
        Package vars;
        Package blocks;
        if (change.vars.added > 0) {
            problem = vars.Parse(change.vars.text, Kind::kVar, change.vars.added);
        }
        if (problem.empty() && change.blocks.added > 0) {
            const Kind kind = id.type == PageType::kCode        ? Kind::kSub
                              : id.type == PageType::kDataType  ? Kind::kDataType
                              : id.type == PageType::kGlobalVar ? Kind::kGlobalVar
                                                                : Kind::kDllCommand;
            problem = blocks.Parse(change.blocks.text, kind, change.blocks.added);
        }
        if (!problem.empty()) {
            return;
        }
        const Editor page(id);
        void* const editor = page.get();
        if (!editor) {
            reason = Reason::kFailed;
            problem = "IDE 不能打开这一页";
            return;
        }
        Slots var_slots = VarSlots(id, editor);
        Slots slots = BlockSlots(id, editor);
        const std::optional<Range> var_range = Locate(var_slots, change.vars, change.var_count);
        const std::optional<Range> range = Locate(slots, change.blocks, change.block_count);
        const int empty_rows = id.type == PageType::kCode ? kEmptyTableHead : id.type == PageType::kGlobalVar ? 1 : 0;
        if (!var_range || !range || EndRow(slots, EndRow(var_slots, empty_rows)) != RowCount(editor)) {
            problem = "这一页的结构和预期不同，没有修改";
            return;
        }
        if (id.type == PageType::kCode && !change.blocks.empty()) {
            problem = CheckFolded(slots, *range);
            if (!problem.empty()) {
                return;
            }
        }

        void* const current = At<void*>(kCurrentEditor);
        const bool typing = current && IsTyping(current);
        if (const int row = Field<int>(editor, kCaretRow);
            typing && current == editor && (Overlaps(var_slots, *var_range, row) || Overlaps(slots, *range, row))) {
            reason = Reason::kBusy;
            problem = "用户正在编辑要修改的这一处，没有修改。请稍后再试；如果一直这样，请让用户把光标移到别的地方";
            return;
        }

        touched = true;
        const int undo_position = UndoPosition();
        const PauseDrawing pause(editor);
        Position position(editor);
        {
            ViewState view(editor);
            entries::BeginUndo(entries::kUndo, view.get());
        }
        entries::ClearSelection(editor, nullptr, 1, 0);
        // 记录行数变化，好把用户的光标移到对应的位置。
        const auto apply = [&](const Slots& before, Range part, int empty_row, auto work) {
            const int rows = RowCount(editor);
            const int first = part.begin < static_cast<int>(before.size()) ? before[part.begin].row : EndRow(before, empty_row);
            const int removed = part.end > part.begin ? before[part.end - 1].row + before[part.end - 1].rows - first : 0;
            work();
            position.Shift(first, removed, removed + RowCount(editor) - rows);
        };
        if (!change.vars.empty()) {
            apply(var_slots, *var_range, kEmptyTableHead,
                  [&] { ChangeVars(editor, var_slots, *var_range, kTableHead, change.vars.added > 0, vars); });
            slots = BlockSlots(id, editor);  // 后面的行号变了
        }
        if (!change.blocks.empty()) {
            const bool insert = change.blocks.added > 0;
            apply(slots, *range, RowCount(editor), [&] {
                if (id.type == PageType::kCode) {
                    ChangeSubs(editor, slots, *range, insert, blocks);
                    MaskFlows(id, editor, range->begin, change.blocks);
                } else if (id.type == PageType::kGlobalVar) {
                    ChangeVars(editor, slots, *range, 1, insert, blocks);
                } else {
                    ChangeObjects(id, editor, slots, *range, insert, blocks);
                }
            });
        }
        entries::ClearSelection(editor, nullptr, 1, 0);
        entries::FixCaret(editor, nullptr);
        if (!page.hidden()) {
            position.Restore();
        }
        {
            ViewState view(editor);
            entries::CommitUndo(entries::kUndo, view.get());
        }

        FormatPage(id, result.text);
        result.matched = code_text::SameCode(result.text, wanted);
        if (!result.matched) {
            Revert(undo_position);
            std::string restored;
            if (!FormatPage(id, restored) || restored != expected) {
                reason = Reason::kFailed;
                problem = "写入的结果不对，而且没能恢复原来的内容。请让用户检查这一页，必要时用备份恢复";
            }
            return;
        }
        g_own_undo_position = UndoPosition();
        g_typing_view = typing ? View(current) : std::string();
    });
    if (code != 0) {
        Fail("修改页", code, touched);
    }
    if (!problem.empty()) {
        throw Error(reason, problem);
    }
    return result;
}

}  // namespace project
