#include "ide/page_writer.h"

#include <windows.h>
#include <imm.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ide/access.h"
#include "ide/code_text.h"
#include "ide/entries.h"
#include "ide/folds.h"
#include "ide/gbk.h"
#include "ide/rename.h"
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
constexpr std::size_t kSelection = 0xC0;       // 选中的行，若干对首行和末行
constexpr std::size_t kSelectionBytes = 0xC8;  // 它的长度，0 表示没有选中整行

constexpr std::uintptr_t kCurrentEditor = 0x675B44;  // 用户正在用的编辑器

// 全部打开着的编辑器。
std::span<void* const> OpenEditors() {
    return {At<void* const*>(0x675B34), static_cast<std::size_t>(std::max(At<int>(0x675B38), 0))};
}

// 调用对象的虚函数，slot 是虚表里的字节偏移。
template <class Result, class... Arguments>
Result Virtual(void* object, std::size_t slot, Arguments... arguments) {
    void* const function = Field<void*>(Field<void*>(object, 0), slot);
    return reinterpret_cast<Result(__thiscall*)(void*, Arguments...)>(function)(object, arguments...);
}

int RowCount(void* editor) {
    return entries::GetRowCount(static_cast<entries::PageView*>(editor));
}

// ---------------------------------------------------------------- 只有这里用的内部入口

// 把缓冲区里从 offset 起的 old_size 字节换成 data，并记入撤销。用在子程序的代码上，撤销和重做时 IDE 会自己重建索引。
const auto ReplaceBytes = reinterpret_cast<void(__thiscall*)(entries::Buffer* code, int offset, int old_size, const void* data,
                                                             int size, std::uint32_t sub_id)>(ide_version::Moved(0x50C440));
// 代码里一个单元的字节数：语句的全部数据，或者 1 字节的标记。
const auto GetUnitSize = reinterpret_cast<int(__stdcall*)(const char* unit)>(ide_version::Moved(0x4EE210));
// 内容变了以后重算布局并重画，all 为 1 时其他打开着的页也重画。
const auto RefreshEditor = reinterpret_cast<int(__thiscall*)(void* editor, int all, int now)>(ide_version::Moved(0x4CA1A0));
// 从缓冲区里去掉一段，剩下的往前移。
const auto RemoveBytes = reinterpret_cast<int(__thiscall*)(entries::Buffer*, int offset, int size)>(ide_version::Moved(0x4922F0));

struct Signature {
    std::uintptr_t address;
    std::string_view bytes;
};

// 防止入口被别的插件改过。第一次用到时 Enable 已经核对过，这里防的是后来才改的。
const Signature kSignatures[] = {
    {0x50C440, {"\xA1\x5C\x62\x67\x00\x83\xEC\x18\x83\xF8\xFF\x53\x8B\x5C\x24\x20", 16}},
    {0x4EE210, {"\x56\x8B\x74\x24\x08\x8A\x06\x50\xE8\x83\xFF\xFF\xFF\x83\xC4\x04", 16}},
    {0x4CA1A0, {"\x53\x56\x57\x8B\xF9\x8B\x07\xFF\x90\xDC\x00\x00\x00\x8B\x4F\x1C", 16}},
    {0x4922F0, {"\x53\x55\x56\x8B\x74\x24\x10\x83\xFE\xFF\x8B\xE9\x75\x21\x8B\x45", 16}},
    {0x50D710, {"\x51\x53\x8B\x5C\x24\x14\x56\x8B\x74\x24\x10\x8B\x46\x44\x3B\xC3", 16}},
};

// 第一个和预期不同的入口，都一致时为 0。
std::uintptr_t ChangedEntry() {
    for (const Signature& signature : kSignatures) {
        const bool same = ide_version::Current() != ide_version::Id::k595  // 上面的机器码是 5.95 的
                              ? entries::Unchanged(signature.address)
                              : std::memcmp(reinterpret_cast<const void*>(signature.address), signature.bytes.data(),
                                            signature.bytes.size()) == 0;
        if (!same) {
            return signature.address;
        }
    }
    return 0;
}

// 记录集合里第 index 条记录的内容。变量的开头是 4 字节类型和 2 字节标志。
void* RecordAt(const void* records, int index) {
    const int count = RecordCount(records);
    auto* const data = Field<std::uint32_t*>(records, 0x10);
    return reinterpret_cast<std::byte*>(data + 2 * count) + data[count + index] + 4;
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
    // 给数据类型的成员设上“传址”：第几个类型的第几个成员。
    std::string SetByAddress(const std::vector<std::pair<int, int>>& members);
    entries::Package* get() { return &package_; }
    void* sub(int index) const { return Table(&Field<std::byte>(&package_, kSubs)).object(static_cast<std::uint32_t>(index)); }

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

// “传址”是成员记录里的标志 2。解析器只对参数认这个词，对成员不认。
std::string Package::SetByAddress(const std::vector<std::pair<int, int>>& members) {
    constexpr std::size_t kMembers = 0x0C;
    constexpr std::uint16_t kByAddress = 2;
    const Table types(&Field<std::byte>(&package_, kDataTypes));
    for (const auto& [type, member] : members) {
        void* const records = static_cast<std::uint32_t>(type) < types.count
                                  ? &Field<std::byte>(types.object(static_cast<std::uint32_t>(type)), kMembers)
                                  : nullptr;
        if (!records || member >= RecordCount(records)) {
            return "IDE 解析出的数据类型成员个数不对。请检查成员行的写法";
        }
        Field<std::uint16_t>(RecordAt(records, member), 4) |= kByAddress;
    }
    return {};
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
    for (void* const editor : OpenEditors()) {
        const auto& view = Field<entries::PageView>(editor, 0);
        if (view.type == static_cast<std::uint32_t>(id.type) && (!assembly || view.assembly == assembly)) {
            editor_ = editor;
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

// 编辑器里的一行，和读取时的写法相同，不带行首行尾的空格。
std::string RowTextOf(void* editor, int row) {
    entries::Buffer buffer;
    entries::InitBuffer(&buffer);
    entries::FormatRows(static_cast<entries::PageView*>(editor), row, row, &buffer, 0);
    std::string_view text(buffer.data, buffer.length);
    text = text.substr(0, text.find("\r\n"));
    const std::size_t first = text.find_first_not_of(' ');
    std::string result(first == std::string_view::npos ? text.substr(0, 0)
                                                       : text.substr(first, text.find_last_not_of(' ') - first + 1));
    entries::FreeBuffer(&buffer);
    return result;
}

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

using RowKeys = std::vector<std::string>;  // 每一行一项，内容相同就是同一行

// 按先后顺序配对改动前后的行，尽量多配上。返回原来的每一行现在是第几行，被改掉或去掉的是 -1。
std::vector<int> MatchRows(const RowKeys& before, const RowKeys& after) {
    std::vector<int> result(before.size(), -1);
    std::size_t first = 0;
    std::size_t before_end = before.size();
    std::size_t after_end = after.size();
    for (; first < before_end && first < after_end && before[first] == after[first]; ++first) {
        result[first] = static_cast<int>(first);
    }
    while (before_end > first && after_end > first && before[before_end - 1] == after[after_end - 1]) {
        result[--before_end] = static_cast<int>(--after_end);
    }
    const std::size_t rows = before_end - first;
    const std::size_t columns = after_end - first;
    constexpr std::size_t kLimit = 1'000'000;  // 再多就不细分，中间整段都算改掉了
    if (rows == 0 || columns == 0 || rows * columns > kLimit) {
        return result;
    }
    // length(i, j) 是 before 从 i 起、after 从 j 起最多能配上几行。
    std::vector<std::uint32_t> table((rows + 1) * (columns + 1));
    const auto length = [&](std::size_t i, std::size_t j) -> std::uint32_t& { return table[i * (columns + 1) + j]; };
    for (std::size_t i = rows; i-- > 0;) {
        for (std::size_t j = columns; j-- > 0;) {
            length(i, j) = before[first + i] == after[first + j] ? length(i + 1, j + 1) + 1
                                                                 : std::max(length(i + 1, j), length(i, j + 1));
        }
    }
    for (std::size_t i = 0, j = 0; i < rows && j < columns;) {
        if (before[first + i] == after[first + j]) {
            result[first + i++] = static_cast<int>(first + j++);
        } else if (length(i + 1, j) >= length(i, j + 1)) {
            ++i;
        } else {
            ++j;
        }
    }
    return result;
}

// 打开着的页的光标、选中的行和滚动位置，修改后跟着原来的那一行走。
class Position {
public:
    explicit Position(void* editor)
        : editor_(editor),
          row_(Field<int>(editor, kCaretRow)),
          column_(Field<int>(editor, kCaretColumn)),
          select_start_(Field<int>(editor, kSelectStart)),
          position_(Field<int>(editor, kCaretPosition)),
          top_(entries::GetScroll(editor, 1)) {
        const auto* const rows = Field<const int*>(editor, kSelection);
        for (std::uint32_t i = 0; i + 1 < Field<std::uint32_t>(editor, kSelectionBytes) / sizeof(int); i += 2) {
            selected_.emplace_back(rows[i], rows[i + 1]);
        }
    }

    // 有没有哪个位置在从第 first 行起的 count 行里。没有时不用逐行对照。
    bool Within(int first, int count) const {
        const auto within = [&](int begin, int end) { return begin < first + count && end >= first; };
        return within(row_, row_) || within(top_, top_) ||
               std::ranges::any_of(selected_, [&](const auto& each) { return within(each.first, each.second); });
    }

    // 从第 first 行起的 removed 行换成了 added 行，这些行里没有要跟着走的位置。
    void Shift(int first, int removed, int added) {
        Move(first, std::vector<int>(static_cast<std::size_t>(removed), -1), added);
    }

    // 从第 first 行起的 before 换成了 after。
    void Follow(int first, const RowKeys& before, const RowKeys& after) {
        Move(first, MatchRows(before, after), static_cast<int>(after.size()));
    }

    // 第 first 行起的 count 行要改了，从行的文字上却看不出来（折叠着），选中了也不再选着。
    void Deselect(int first, int count) {
        std::erase_if(selected_, [&](const auto& each) { return each.first < first + count && each.second >= first; });
    }

    int row() const { return row_; }

    void Restore() const {
        entries::MoveCaret(editor_, row_, column_, 0, 1, 1);
        Field<int>(editor_, kSelectStart) = select_start_;
        Field<int>(editor_, kCaretPosition) = position_;
        entries::FixCaret(editor_, nullptr);
        for (const auto& [first, last] : selected_) {
            entries::SelectRows(editor_, first, last);
        }
        entries::ScrollToRow(editor_, top_);
    }

private:
    // moved 是从第 first 行起的每一行现在是其中的第几行，-1 表示被改掉或去掉了。它们一共变成了 added 行。
    void Move(int first, const std::vector<int>& moved, int added) {
        const int removed = static_cast<int>(moved.size());
        // 没变的那一行现在在哪里，被改掉或去掉时是 -1。
        const auto find = [&](int row) {
            if (row < first || row >= first + removed) {
                return row < first ? row : row + added - removed;
            }
            const int at = moved[static_cast<std::size_t>(row - first)];
            return at < 0 ? -1 : first + at;
        };
        // 选中的行只要有一行变了，或者中间多了、少了，就不再选着，免得用户接着删掉没看过的内容。
        std::erase_if(selected_, [&](std::pair<int, int>& each) {
            const int begin = find(each.first);
            for (int row = each.first; row <= each.second; ++row) {
                if (begin < 0 || find(row) != begin + row - each.first) {
                    return true;
                }
            }
            each = {begin, begin + each.second - each.first};
            return false;
        });
        for (int* const row : {&row_, &top_}) {
            if (const int found = find(*row); found >= 0) {
                *row = found;
                continue;
            }
            // 这一行自己变了，放到前后两个没变的行之间的对应位置。中间没有剩下的行时，放到后面那一行。
            int above = *row - 1;
            while (above >= first && find(above) < 0) {
                --above;
            }
            int below = *row + 1;
            while (find(below) < 0) {
                ++below;
            }
            const int begin = above < first ? first : find(above) + 1;
            const int end = find(below);
            const int target = begin < end ? std::min(begin + *row - above - 1, end - 1) : begin;
            *row = std::min(target, first + std::max(added - 1, 0));
        }
    }

    void* const editor_;
    int row_;
    int column_;
    int select_start_;
    int position_;
    int top_;
    std::vector<std::pair<int, int>> selected_;  // 选中的几段行：首行和末行
};

// ---------------------------------------------------------------- 声明占的行

// 页里的一个声明。没有名字的变量、数据类型和 DLL 命令也占行，但 IDE 输出文本时会跳过它们。
struct Slot {
    int row;
    int rows;
    bool printed;
    bool folded;  // 子程序被用户折叠进一组，整组的行都算在第一个上
    void* sub;    // 子程序对象，其他声明为空
    std::uint32_t id;  // 子程序的编号
};
using Slots = std::vector<Slot>;

constexpr int kTableHead = 3;  // 有内容的表格前面多出的行：标题、内容、下一级标题
constexpr int kEmptyTableHead = 2;

void Add(Slots& slots, int& row, int rows, bool printed, bool folded = false, void* sub = nullptr, std::uint32_t id = 0) {
    slots.push_back({row, rows, printed, folded, sub, id});
    row += rows;
}

// 记录集合里第 index 个变量的编号和名称。
std::pair<std::uint32_t, const char*> VarAt(void* records, int index) {
    return {Field<const std::uint32_t*>(records, 0x10)[index], Virtual<const char*>(records, 0x14, RecordAt(records, index))};
}

// 记录集合里的变量，每个占一行。
void AddVars(Slots& slots, int& row, void* records, bool skip_hidden) {
    for (int i = 0; i < RecordCount(records); ++i) {
        if (!skip_hidden || !Virtual<int>(records, 0x1C, i)) {
            Add(slots, row, 1, *VarAt(records, i).second != '\0');
        }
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
            void* sub = subs.find(ids[i]);
            const auto flags = Field<std::uint32_t>(sub, 0x10);
            const bool group_start = flags & 0x10;
            const bool group_end = flags & 0x20;
            if (depth > 0 || group_start) {
                Add(slots, row, depth == 0 ? 2 : 0, true, true, sub, ids[i]);
                depth += (group_start ? 1 : 0) - (group_end ? 1 : 0);
                continue;
            }
            Add(slots, row,
                std::max(VarRows(&Field<std::byte>(sub, 0x38), kTableHead), kEmptyTableHead) +
                    VarRows(&Field<std::byte>(sub, 0x18), 1) + CodeRows(sub),
                true, false, sub, ids[i]);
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

// 折叠的一组里，占着行的是第一个。
const Slot& HeadOf(const Slots& slots, int index) {
    while (index > 0 && slots[static_cast<std::size_t>(index)].folded && slots[static_cast<std::size_t>(index)].rows == 0) {
        --index;
    }
    return slots[static_cast<std::size_t>(index)];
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
        // 新子程序总是插在光标所在的子程序后面，那里折叠着就插在整组后面；光标在表头时插在最前面。
        InsertAt(editor, range.begin == 0 ? 0 : HeadOf(slots, range.begin - 1).row, false, package);
    }
}

// ---------------------------------------------------------------- 子程序的代码

constexpr std::size_t kCode = 0xBC;          // 子程序里存代码的缓冲区
constexpr std::size_t kRowOffsets = 0x60;    // 编辑器里每一行在代码里的位置

constexpr std::size_t kStatementId = 1;      // 命令编号在语句里的位置
constexpr std::size_t kStatementLibrary = 5;
constexpr std::size_t kStatementFlags = 7;
constexpr std::uint16_t kBlockFlag = 0x08;  // 被屏蔽的程序块的开头，是一条注释，命令编号处存的是后面有多少字节属于它
constexpr std::uint16_t kUncheckedFlag = 0x40;  // 还是原文，没有检查过或者检查不通过
constexpr std::uint16_t kNoCommand = 0xFFFF;    // 没有命令的语句：空行和注释

// 空行就是没有命令、原文和备注都是空的语句。
constexpr char kBlankStatement[] = {0x6A, 0, 0, 0, 0, -1, -1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x36, 1};

std::string_view CodeOf(const void* sub) {
    const auto& buffer = Field<entries::Buffer>(sub, kCode);
    return buffer.length ? std::string_view(buffer.data, buffer.length) : std::string_view();
}

// 代码里对应一行文本的部分。
struct Unit {
    std::size_t begin;      // 连同前面不输出文本的标记
    std::size_t statement;  // 语句，或者“否则”“默认”“结束”的标记
    std::size_t end;
    bool blank;
};
using Units = std::vector<Unit>;

bool IsStatement(char mark) {
    return mark == 0x6A || mark == 0x6B || mark == 0x6C || mark == 0x6E || mark == 0x70 || mark == 0x71;
}

// 把代码按行分开。有不认识的内容时返回空。
std::optional<Units> SplitCode(std::string_view code) {
    Units units;
    std::size_t begin = 0;
    for (std::size_t at = 0; at < code.size();) {
        const char mark = code[at];
        const std::size_t end = at + (IsStatement(mark) ? static_cast<std::size_t>(GetUnitSize(&code[at])) : 1);
        if (end > code.size()) {
            return std::nullopt;
        }
        if (IsStatement(mark)) {
            const char* const statement = &code[at];
            const auto text = Field<std::uint32_t>(statement, 9);
            units.push_back({begin, at, end, Field<std::uint16_t>(statement, kStatementLibrary) == kNoCommand && text <= 1 &&
                                                 Field<std::uint32_t>(statement, 13 + text) <= 1});
            begin = end;
        } else if (mark == 0x50 || mark == 0x6F || mark == 0x72 || mark == 0x73 || mark == 0x74) {
            units.push_back({begin, at, end, false});  // 否则、默认、如果结束、如果真结束、判断结束
            begin = end;
        } else if (!(mark >= 0x51 && mark <= 0x55) && mark != 0x6D) {
            return std::nullopt;
        }
        at = end;
    }
    return begin == code.size() ? std::optional(std::move(units)) : std::nullopt;
}

// 代码的结构 IDE 能不能接受，见 code_text::IsSoundCode。
bool IsSound(std::string_view code) {
    std::string marks;
    for (std::size_t at = 0; at < code.size();) {
        const char mark = code[at];
        marks += mark;
        at += IsStatement(mark) ? static_cast<std::size_t>(GetUnitSize(&code[at])) : 1;
        if (at > code.size()) {
            return false;
        }
    }
    return code_text::IsSoundCode(marks);
}

// 从 statement 开始的被屏蔽的程序块，它里面的语句占多少字节。不是这种语句时为 0。
//
// 整块屏蔽是 IDE 的功能，和给流程语句加屏蔽不同：语句保持原样，只是不显示、不编译。IDE 输出文本时，
// 会把它们当成普通语句写在注释后面；如果这一块在子程序的末尾，就干脆不输出。
std::uint32_t BlockSize(const char* statement) {
    return IsStatement(*statement) && Field<std::uint16_t>(statement, kStatementLibrary) == kNoCommand &&
                   Field<std::uint16_t>(statement, kStatementFlags) & kBlockFlag
               ? Field<std::uint32_t>(statement, kStatementId)
               : 0;
}

// 子程序里每一行语句自己的数据，不含后面的标记。
RowKeys CodeKeys(const void* sub) {
    const std::string_view code = CodeOf(sub);
    const int* const rows = Field<const int*>(sub, kRowOffsets);
    RowKeys keys;
    for (int i = 0; i < CodeRows(sub); ++i) {
        const char* const unit = code.data() + rows[i];
        keys.emplace_back(unit, IsStatement(*unit) ? static_cast<std::size_t>(GetUnitSize(unit)) : 1);
    }
    return keys;
}

// 参数和局部变量：work(编号, 名称)。
template <class Work>
void ForEachLocal(void* sub, Work work) {
    for (const std::size_t offset : {0x38, 0x18}) {
        void* const records = &Field<std::byte>(sub, offset);
        for (int i = 0; i < RecordCount(records); ++i) {
            const auto [id, name] = VarAt(records, i);
            work(id, name);
        }
    }
}

// 改动之前的一个子程序，语句的数据从这里取。
struct OldSub {
    std::uint32_t id;
    std::string code;
    Units units;
    std::map<int, int> blocks;  // 被屏蔽的程序块：开头是第几行，里面有几行
    bool hidden_tail = false;   // 末尾有一块没有输出，它的内容都算在最后一行里
    std::map<std::uint32_t, std::string> locals;
};
using OldSubs = std::map<int, OldSub>;  // 去掉的第几个子程序

// lines 是文本里的语句行数，和代码对不上时返回空。
std::optional<OldSub> CopySub(const Slot& slot, std::size_t lines) {
    OldSub copy{slot.id, std::string(CodeOf(slot.sub)), {}, {}, false, {}};
    std::optional<Units> units = SplitCode(copy.code);
    if (!units || units->size() < lines) {
        return std::nullopt;
    }
    if (units->size() > lines) {
        if (lines == 0 || BlockSize(&copy.code[(*units)[lines - 1].statement]) != copy.code.size() - (*units)[lines - 1].end) {
            return std::nullopt;
        }
        units->resize(lines);
        units->back().end = copy.code.size();
        copy.hidden_tail = true;
    }
    copy.units = std::move(*units);
    for (std::size_t i = 0; i < copy.units.size(); ++i) {
        const Unit& unit = copy.units[i];
        const std::size_t end = unit.end + BlockSize(&copy.code[unit.statement]);
        if (end > unit.end && !(copy.hidden_tail && i + 1 == copy.units.size())) {
            const auto last = std::ranges::find(copy.units, end, &Unit::end);
            if (last == copy.units.end()) {
                return std::nullopt;
            }
            copy.blocks[static_cast<int>(i)] = static_cast<int>(last - copy.units.begin()) - static_cast<int>(i);
        }
    }
    ForEachLocal(slot.sub, [&](std::uint32_t id, const char* name) { copy.locals[id] = name; });
    return copy;
}

// 被屏蔽的程序块要整块留着：里面少一行、多一行，或者有一行要重新写，都会让 IDE 开始编译它，或者丢掉没输出的部分。
bool KeepsBlocks(const OldSub& old, int old_index, const std::vector<CodeLine>& lines) {
    const auto place = [&](int line) {
        const auto found = std::ranges::find_if(
            lines, [&](const CodeLine& each) { return each.source_sub == old_index && each.source_line == line; });
        return found - lines.begin();
    };
    const auto count = static_cast<std::ptrdiff_t>(lines.size());
    for (const auto& [first, size] : old.blocks) {
        const std::ptrdiff_t start = place(first);
        if (start == count) {
            continue;  // 去掉了开头的注释，就是不再屏蔽
        }
        for (int i = 1; i <= size; ++i) {
            if (start + i >= count || lines[static_cast<std::size_t>(start + i)].source_sub != old_index ||
                lines[static_cast<std::size_t>(start + i)].source_line != first + i) {
                return false;
            }
        }
    }
    return !old.hidden_tail || place(static_cast<int>(old.units.size()) - 1) == count - 1;
}

// 语句里的参数和局部变量用的是编号，换成 target 里同名变量的编号。有一个找不到就返回 false。
bool Relocate(std::string& statement, const OldSub& source, void* target) {
    constexpr char kVariable = 0x38;  // 后面跟着变量编号
    std::map<std::string, std::uint32_t> ids;
    for (std::size_t at = 0; (at = statement.find(kVariable, at)) != std::string::npos;) {
        const auto local = at + 5 <= statement.size() ? source.locals.find(Field<std::uint32_t>(&statement[at], 1))
                                                      : source.locals.end();
        if (local == source.locals.end()) {
            ++at;
            continue;
        }
        if (ids.empty()) {
            ForEachLocal(target, [&](std::uint32_t id, const char* name) { ids.emplace(name, id); });
        }
        const auto found = ids.find(local->second);
        if (found == ids.end()) {
            return false;
        }
        Field<std::uint32_t>(&statement[at], 1) = found->second;
        at += 5;
    }
    return true;
}

struct Composed {
    std::string code;
    std::vector<int> unmasked;  // 还要屏蔽的流程语句是第几行
    std::vector<int> fresh;     // 新写的语句在 code 里的位置，不含空行
};

// 拼出子程序的新代码：parsed 是 IDE 解析新文本得到的，流程的结构以它为准；没改的语句用原来的数据；空行按要求补齐。
// target 是代码要放进去的子程序。行数对不上时返回空；结构不完整时也返回空，说明有的行我们和 IDE 认成了不同的语句，
// 空行没有补在 IDE 要求的地方。这时工程里留的是 IDE 自己解析出来的，由调用者核对内容、不一样就退回。
std::optional<Composed> Compose(std::string_view parsed, const std::vector<CodeLine>& lines, const OldSubs& old,
                                const Slot& target) {
    const std::optional<Units> units = SplitCode(parsed);
    if (!units) {
        return std::nullopt;
    }
    Composed result;
    std::vector<std::size_t> ends;  // 每一行在新代码里的末尾
    std::vector<bool> kept;         // 是不是沿用了原来的数据
    std::size_t next = 0;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        const CodeLine& line = lines[i];
        const OldSub* const source = line.source_line >= 0 ? &old.at(line.source_sub) : nullptr;
        const auto original = [&] {
            const Unit& unit = source->units[static_cast<std::size_t>(line.source_line)];
            return source->code.substr(unit.statement, unit.end - unit.statement);
        };
        if (line.blank) {
            result.code += source ? original() : std::string(kBlankStatement, sizeof(kBlankStatement));
            ends.push_back(result.code.size());
            kept.push_back(source != nullptr);
            continue;
        }
        while (next < units->size() && (*units)[next].blank) {
            ++next;
        }
        if (next == units->size()) {
            return std::nullopt;
        }
        const Unit& unit = (*units)[next++];
        result.code += parsed.substr(unit.begin, unit.statement - unit.begin);
        std::string statement(parsed.substr(unit.statement, unit.end - unit.statement));
        bool reused = false;
        if (source && IsStatement(statement[0])) {
            std::string copy = original();
            if (copy[0] == statement[0] && (source->id == target.id || Relocate(copy, *source, target.sub))) {
                statement = std::move(copy);
                reused = true;
            }
        }
        if (line.masked && !reused) {
            result.unmasked.push_back(static_cast<int>(i));
        } else if (!reused && IsStatement(statement[0])) {
            result.fresh.push_back(static_cast<int>(result.code.size()));
        }
        result.code += statement;
        ends.push_back(result.code.size());
        kept.push_back(reused);
    }
    if (std::any_of(units->begin() + static_cast<std::ptrdiff_t>(next), units->end(),
                    [](const Unit& unit) { return !unit.blank; })) {
        return std::nullopt;
    }

    // 被屏蔽的程序块里可能有改用原文的语句，长度变了，所以重新算一遍它的字节数。
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (!kept[i]) {
            continue;
        }
        const OldSub& source = old.at(lines[i].source_sub);
        const auto block = source.blocks.find(lines[i].source_line);
        if (block != source.blocks.end() && i + static_cast<std::size_t>(block->second) < ends.size()) {
            const Unit& unit = source.units[static_cast<std::size_t>(lines[i].source_line)];
            Field<std::uint32_t>(&result.code[ends[i] - (unit.end - unit.statement)], kStatementId) =
                static_cast<std::uint32_t>(ends[i + static_cast<std::size_t>(block->second)] - ends[i]);
        }
    }
    if (!IsSound(result.code)) {
        return std::nullopt;
    }
    return result;
}

// 把子程序的代码换成 code，只记录和替换有变化的一段。
void ReplaceCode(const Slot& slot, std::string_view code) {
    const std::string_view old = CodeOf(slot.sub);
    if (old == code) {
        return;
    }
    // 去掉两头相同的部分，都退到一行的边界上。
    const auto same = [&](std::size_t limit, auto a, auto b) {
        std::size_t count = 0;
        while (count < limit && *a++ == *b++) {
            ++count;
        }
        return count;
    };
    const Units units = SplitCode(old).value_or(Units());
    const std::size_t head = same(std::min(old.size(), code.size()), old.begin(), code.begin());
    std::size_t begin = 0;
    for (const Unit& unit : units) {
        if (unit.begin <= head) {
            begin = unit.begin;
        }
    }
    const std::size_t tail = same(std::min(old.size(), code.size()) - begin, old.rbegin(), code.rbegin());
    std::size_t end = old.size();
    for (std::size_t i = units.size(); i-- > 0 && units[i].begin >= old.size() - tail;) {
        end = units[i].begin;
    }
    const std::string_view replacement = code.substr(begin, code.size() - (old.size() - end) - begin);
    ReplaceBytes(&Field<entries::Buffer>(slot.sub, kCode), static_cast<int>(begin), static_cast<int>(end - begin),
                 replacement.data(), static_cast<int>(replacement.size()), slot.id);
    entries::RebuildIndexes(slot.sub, -1);
}

// 屏蔽刚写入的流程语句。lines 是子程序里的第几行语句。有不能屏蔽的就返回第一条，没有时为空。
//
// IDE 的解析器不认屏蔽的写法，所以先按没屏蔽的写入，让 IDE 检查，再屏蔽。屏蔽的代码里常有 IDE 已经认不出的
// 名称（子程序删掉了、缺模块），检查通不过，所以和原来相同的语句都直接用原来的数据，不走这里。
std::string MaskFlows(void* editor, const Slot& slot, const std::vector<int>& lines) {
    const int first_row = slot.row + slot.rows - CodeRows(slot.sub);
    for (const int line : lines) {
        const std::string unknown = ToGbk(L"第 " + std::to_wstring(line + 1) + L" 行语句");  // 正常不会用到
        // 语句检查以后长度会变，所以每次都重新取。
        const std::optional<Units> units = SplitCode(CodeOf(slot.sub));
        if (!units || static_cast<std::size_t>(line) >= units->size()) {
            return unknown;
        }
        const std::size_t offset = (*units)[static_cast<std::size_t>(line)].statement;
        const int* const rows = Field<const int*>(slot.sub, kRowOffsets);
        const int* const end = rows + CodeRows(slot.sub);
        const int* const found = std::find(rows, end, static_cast<int>(offset));
        if (found == end) {
            return unknown;
        }
        const int row = first_row + static_cast<int>(found - rows);
        const std::string text = RowTextOf(editor, row);
        entries::WithOriginalCheck([&] { entries::CheckStatement(editor, row, 0, 0, 1); });
        if (Field<std::uint16_t>(CodeOf(slot.sub).data() + offset, kStatementFlags) & kUncheckedFlag) {
            return text;
        }
        entries::ClearSelection(editor, nullptr, 1, 0);
        entries::SelectRows(editor, row, row);
        entries::WithOriginalCheck([&] { entries::MaskStatements(editor, 1); });  // 它也会检查还是原文的语句
        entries::ClearSelection(editor, nullptr, 1, 0);  // 还选着的话，下一处改动会把这一行也删掉
    }
    return {};
}

// 第 index 个子程序的流程语句 IDE 解析不出完整的结构，说明是哪里不对。text 是整页内容。
std::string FlowProblem(const std::string& text, std::size_t index) {
    const std::vector<std::vector<code_text::BodyLine>> bodies = code_text::Bodies(text, false);
    for (const code_text::BodyLine& line : index < bodies.size() ? bodies[index] : std::vector<code_text::BodyLine>()) {
        const std::string statement = GbkToUtf8(line.text);
        if (statement.starts_with('.') && !code_text::IsBlockStatement(statement)) {
            return "第 " + std::to_string(line.line) + " 行的“" + statement + "”IDE 不认识，没有修改。"
                   "以点开头的只能是流程语句，名称后面是括号，例如“.如果 (甲 ＝ 1)”";
        }
    }
    return "流程语句没有配对，没有修改。请检查每个“.如果”“.如果真”“.判断开始”和循环有没有自己的分支和结束行，顺序对不对";
}

// 代码页里的一处改动，下标都从 BlockChange 的第一个子程序数起。
struct SubStep {
    Range removed;                     // 去掉哪几个子程序。换语句时只有一个
    Range added;                       // 换成哪几个
    std::optional<Composed> code;      // 不为空表示只换语句，这是新的代码
    std::unique_ptr<Package> package;  // 要插入的子程序，为空时用整份解析结果
};

// 把改动拆成几处：没变的子程序不动，声明没变的只换语句，其余的连声明一起换掉。parsed 是全部新文本的解析结果。
// 不改动工程。不能修改时在 problem 里说明原因。
std::vector<SubStep> PlanSteps(const BlockChange& change, std::vector<SubChange>& subs, const Slots& slots, int first_slot,
                               const std::string& expected, const std::string& wanted, Package& parsed, OldSubs& old,
                               std::string& problem) {
    const auto slot = [&](int removed) -> const Slot& { return slots[static_cast<std::size_t>(first_slot + removed)]; };
    const auto copy = [&](int removed, std::size_t lines) {
        if (old.contains(removed)) {
            return true;
        }
        std::optional<OldSub> sub = CopySub(slot(removed), lines);
        if (!sub) {
            problem = "子程序“" + GbkToUtf8(Text(slot(removed).sub, 0)) + "”的代码和 IDE 输出的文本对不上，没有修改";
            return false;
        }
        old.emplace(removed, std::move(*sub));
        return true;
    };

    std::vector<std::vector<code_text::BodyLine>> old_bodies;
    std::vector<std::vector<code_text::BodyLine>> new_bodies;
    for (std::size_t j = 0; j < subs.size(); ++j) {
        SubChange& sub = subs[j];
        if (sub.unchanged || (sub.old >= 0 && !copy(sub.old, static_cast<std::size_t>(sub.old_lines)))) {
            if (!problem.empty()) {
                return {};
            }
            continue;
        }
        // 屏蔽的语句可能是从别的子程序挪来的，重新写往往通不过检查，所以到处找一遍。这种情况很少，用到时才找。
        for (std::size_t k = 0; k < sub.lines.size(); ++k) {
            CodeLine& line = sub.lines[k];
            if (!line.masked || line.source_line >= 0) {
                continue;
            }
            if (new_bodies.empty()) {
                old_bodies = code_text::Bodies(expected, false);
                new_bodies = code_text::Bodies(wanted, true);
            }
            const std::size_t place = static_cast<std::size_t>(change.first) + j;
            if (place >= new_bodies.size() || k >= new_bodies[place].size()) {
                continue;
            }
            for (int i = 0; i < change.removed && line.source_line < 0; ++i) {
                const auto& body = old_bodies[static_cast<std::size_t>(change.first + i)];
                const auto found = std::ranges::find(body, new_bodies[place][k].text, &code_text::BodyLine::text);
                if (found != body.end()) {
                    if (!copy(i, body.size())) {
                        return {};
                    }
                    line.source_sub = i;
                    line.source_line = static_cast<int>(found - body.begin());
                }
            }
        }
    }

    // 流程没有配对，或者有的行 IDE 不认识时，它解析出来的结构也可能是坏的，放进工程就会崩溃。
    for (std::size_t j = 0; j < subs.size(); ++j) {
        if (!subs[j].unchanged && !IsSound(CodeOf(parsed.sub(static_cast<int>(j))))) {
            problem = FlowProblem(wanted, static_cast<std::size_t>(change.first) + j);
            return {};
        }
    }

    for (const SubChange& sub : subs) {
        if (sub.old >= 0 && !sub.unchanged && !KeepsBlocks(old.at(sub.old), sub.old, sub.lines)) {
            problem = "子程序“" + GbkToUtf8(Text(slot(sub.old).sub, 0)) + "”里有被屏蔽的程序块，这次修改会影响到它，没有修改。"
                      "以“*** 被屏蔽的程序块 ***”开头的一整块要原样保留，在末尾时后面不能再加语句（IDE 没有输出它里面的代码）；"
                      "确实要改就请让用户先在 IDE 里取消屏蔽";
            return {};
        }
    }

    // 解析结果里的流程语句，支持库序号总是 0，指核心支持库。它在工程里也要排在第一个，数据才能直接拿来用。
    constexpr std::size_t kLibraryNames = 0x98;
    const void* const libraries = Field<const void*>(kProject, kLibraryNames);
    const bool same_library = libraries && Text(libraries, 0).starts_with("krnln\r");  // 名称后面是 GUID 和版本
    std::vector<SubStep> steps;
    Range removed{0, 0};
    Range added{0, 0};
    const auto flush = [&] {
        if (removed.end > removed.begin || added.end > added.begin) {
            steps.push_back({removed, added, std::nullopt, nullptr});
        }
    };
    for (int j = 0; j < change.added; ++j) {
        const SubChange& sub = subs[static_cast<std::size_t>(j)];
        std::optional<Composed> code;
        if (sub.in_place && !sub.unchanged && same_library) {
            code = Compose(CodeOf(parsed.sub(j)), sub.lines, old, slot(sub.old));
        }
        if (!sub.unchanged && !code) {
            continue;  // 连声明一起换，留到 flush
        }
        removed.end = sub.old;
        added.end = j;
        flush();
        if (code) {
            steps.push_back({{sub.old, sub.old + 1}, {j, j + 1}, std::move(code), nullptr});
        }
        removed = {sub.old + 1, sub.old + 1};
        added = {j + 1, j + 1};
    }
    removed.end = change.removed;
    added.end = change.added;
    flush();

    for (SubStep& step : steps) {
        if (step.code || step.added.end == step.added.begin || step.added.end - step.added.begin == change.added) {
            continue;
        }
        const std::size_t begin = subs[static_cast<std::size_t>(step.added.begin)].text_begin;
        const SubChange& last = subs[static_cast<std::size_t>(step.added.end - 1)];
        step.package = std::make_unique<Package>();
        problem = step.package->Parse(change.text.substr(begin, last.text_begin + last.text_size - begin), Kind::kSub,
                                      step.added.end - step.added.begin);
        if (!problem.empty()) {
            return {};
        }
    }
    return steps;
}

// ---------------------------------------------------------------- 名称指向谁

struct Declared {
    std::uint32_t id;
    std::string name;
};

// 一页里的全部声明，不含参数、局部变量和 DLL 命令的参数。
std::vector<Declared> DeclaredIn(PageId id) {
    std::vector<Declared> found;
    const auto add_vars = [&](void* records) {
        for (int i = 0; i < RecordCount(records); ++i) {
            const auto [number, name] = VarAt(records, i);
            found.push_back({number, name});
        }
    };
    if (id.type == PageType::kCode) {
        if (void* const assembly = Table(Part(kAssemblies)).find(id.object)) {
            add_vars(&Field<std::byte>(assembly, 0x0C));
            const Table subs(Part(kSubs));
            for (std::uint32_t i = 0; i < subs.count; ++i) {
                if (Field<std::uint32_t>(subs.object(i), 0x0C) == id.object) {
                    found.push_back({subs.ids[i], std::string(Text(subs.object(i), 0))});
                }
            }
        }
    } else if (id.type == PageType::kGlobalVar) {
        add_vars(Part(kGlobalVars));
    } else {
        const Table table(Part(id.type == PageType::kDataType ? kDataTypes : kDllCommands));
        for (std::uint32_t i = 0; i < table.count; ++i) {
            found.push_back({table.ids[i], std::string(Text(table.object(i), 0))});
            if (id.type == PageType::kDataType) {
                add_vars(&Field<std::byte>(table.object(i), 0x0C));
            }
        }
    }
    return found;
}

// 用户正在里面打字的是哪一页。
std::optional<PageId> TypingPage(const UndoPoint& point) {
    if (!point.typing()) {
        return std::nullopt;
    }
    const auto& view = Field<entries::PageView>(point.typing(), 0);
    PageId page{static_cast<PageType>(view.type), 0};
    const Table assemblies(Part(kAssemblies));
    for (std::uint32_t i = 0; i < assemblies.count && page.type == PageType::kCode; ++i) {
        page.object = assemblies.object(i) == view.assembly ? assemblies.ids[i] : page.object;
    }
    return page;
}

// 编辑器的第 row 行是一条还是原文的语句时，返回子程序的编号、语句在代码里的位置和文字。
struct LooseRow {
    std::pair<std::uint32_t, int> place;
    std::string text;
};
std::optional<LooseRow> LooseAt(void* editor, int row) {
    if (Field<entries::PageView>(editor, 0).type != static_cast<std::uint32_t>(PageType::kCode)) {
        return std::nullopt;
    }
    for (const Slot& slot : BlockSlots({PageType::kCode, 0}, editor)) {
        const int index = row - (slot.row + slot.rows - (slot.folded ? 0 : CodeRows(slot.sub)));
        if (row < slot.row || row >= slot.row + slot.rows || index < 0) {
            continue;
        }
        const int offset = Field<const int*>(slot.sub, 0x60)[index];
        const char* const statement = CodeOf(slot.sub).data() + offset;
        constexpr int kHead = 13;
        if (!(Field<std::uint16_t>(statement, 7) & 0x40) || entries::GetStatementSize(statement) <= kHead) {
            return std::nullopt;
        }
        return LooseRow{{slot.id, offset}, statement + kHead};
    }
    return std::nullopt;
}

// 比较写入前后的声明，得出哪些是新加的，哪些被换掉以后编号变了、名称没变。
void CompareDeclared(PageId id, const std::vector<Declared>& before, BindRequest& request) {
    const std::vector<Declared> after = DeclaredIn(id);
    const auto ids = [](const std::vector<Declared>& list) {
        std::set<std::uint32_t> found;
        for (const Declared& each : list) {
            found.insert(each.id);
        }
        return found;
    };
    const std::set<std::uint32_t> old_ids = ids(before);
    const std::set<std::uint32_t> new_ids = ids(after);
    std::map<std::string, std::vector<std::uint32_t>> gone;  // 名称前面加上种类
    const auto key = [](const Declared& each) { return static_cast<char>(each.id >> 24) + names::Fold(each.name); };
    for (const Declared& each : before) {
        if (!new_ids.contains(each.id)) {
            gone[key(each)].push_back(each.id);
        }
    }
    constexpr std::uint32_t kSubKind = 0x04;
    for (const Declared& each : after) {
        if (old_ids.contains(each.id) || each.name.empty()) {
            continue;
        }
        request.declared.push_back(each.name);
        const auto old = gone.find(key(each));
        if (old != gone.end() && old->second.size() == 1 && id.type != PageType::kDataType) {
            request.replaced[old->second.front()] = each.id;
            gone.erase(old);
        } else if (each.id >> 24 == kSubKind) {
            request.added.push_back(each.id);
        }
    }
}

// 检查语句以后，除了有几行重新排版，别的都不能变。
bool OnlyReformatted(std::string_view before, std::string_view after, int checked) {
    const auto a = code_text::Lines(before);
    const auto b = code_text::Lines(after);
    int changed = 0;
    for (std::size_t i = 0; i < a.size() && i < b.size(); ++i) {
        changed += a[i] != b[i];
    }
    return a.size() == b.size() && changed <= checked;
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

// ---------------------------------------------------------------- 折叠的子程序

// 用户单独收缩的子程序照常改，改完还是收缩的。IDE 不把收缩记进撤销，但是删掉和插入子程序的记录里带着标志，所以删的时候不展开、
// 插入的带上标志，撤销和重做以后标志也对。子程序包不能动：写入以后用户展开它再撤销，就只剩一半标志，后面的子程序全被收进去。

constexpr std::size_t kSubFlags = 0x10;

std::uint32_t& FlagsOf(void* sub) {
    return Field<std::uint32_t>(sub, kSubFlags);
}

// 页里依次的折叠标志。
std::vector<std::uint32_t> FoldsOf(const Slots& slots) {
    std::vector<std::uint32_t> flags;
    for (const Slot& slot : slots) {
        flags.push_back(slot.sub ? FlagsOf(slot.sub) & folds::kMask : 0);
    }
    return flags;
}

// 有折叠标志的子程序：编号和它的标志。用编号，因为子程序可能被删掉、撤销以后又是另一个对象。
using Folds = std::vector<std::pair<std::uint32_t, std::uint32_t>>;

Folds FoldedIn(const Slots& slots) {
    Folds folded;
    for (const Slot& slot : slots) {
        if (const std::uint32_t flags = slot.sub ? FlagsOf(slot.sub) & folds::kMask : 0) {
            folded.emplace_back(slot.id, flags);
        }
    }
    return folded;
}

// 摘掉这些子程序的折叠标志，或者照记下的放回去。已经不在的跳过。
void TakeFolds(const Folds& folded) {
    for (const auto& [id, flags] : folded) {
        if (void* const sub = Table(Part(kSubs)).find(id)) {
            FlagsOf(sub) &= ~folds::kMask;
        }
    }
}

void PutFolds(const Folds& folded) {
    for (const auto& [id, flags] : folded) {
        if (void* const sub = Table(Part(kSubs)).find(id)) {
            FlagsOf(sub) = (FlagsOf(sub) & ~folds::kMask) | flags;
        }
    }
}

// 换掉 range 里的子程序，或者在它前面插入，会动到子程序包时返回原因。
std::string CheckFolded(const Slots& slots, const std::vector<std::uint32_t>& flags, Range range) {
    const std::optional<folds::Pack> pack = folds::Touched(flags, range.begin, range.end);
    if (!pack) {
        return {};
    }
    const auto name = [&](int index) { return "“" + GbkToUtf8(Text(slots[static_cast<std::size_t>(index)].sub, 0)) + "”"; };
    const bool insert = range.begin == range.end;
    const std::string where = insert ? "要插入的位置" : "要修改的子程序" + name(std::max(range.begin, pack->first));
    const std::string problem = where + "在 IDE 里一个收缩着的子程序包中（从" + name(pack->first) + "到" +
                                (pack->open ? "页尾" : name(pack->last)) + "收成了一行），没有修改。";
    if (!pack->open) {
        return problem + "请让用户先在 IDE 里展开这个包，展开后不能再收成一组";
    }
    return problem + "这个包缺少结束标志，IDE 自己也展不开它，里面的子程序目前只能读，请告诉用户" +
           (insert ? "。新的子程序可以加在" + name(pack->first) + "前面" : "");
}

// 新文本里的每个子程序该带的折叠标志：由原来的改来的，和原来一样；新加的没有。range 里的换成了 subs，它们解析以后在 parsed 里。
// 要在改动以前算。
std::vector<std::uint32_t> KeptFolds(const Slots& slots, const std::vector<std::uint32_t>& flags, Range range,
                                     const std::vector<SubChange>& subs, const Package& parsed) {
    std::vector<std::uint32_t> kept(subs.size());
    for (std::size_t j = 0; j < subs.size(); ++j) {
        const int old = subs[j].old;
        if (old < 0) {
            continue;
        }
        // SubChange::old 会把“去掉一个、别处又加一个”也当成改名，好沿用语句。这里名称变了时，前后两个也还挨着才算。
        const int before = j == 0 ? -1 : subs[j - 1].old;
        const int after = j + 1 < subs.size() ? subs[j + 1].old : range.end - range.begin;
        const auto index = static_cast<std::size_t>(range.begin + old);
        if ((before == old - 1 && after == old + 1) || Text(slots[index].sub, 0) == Text(parsed.sub(static_cast<int>(j)), 0)) {
            kept[j] = flags[index];
        }
    }
    return kept;
}

int UndoPosition() {
    return At<int>(kUndoPosition);
}

// ---------------------------------------------------------------- 用户正在打字

// IDE 没有单独的行内编辑框，用户打的每个字立即成为工程的内容，各自提交。所以没有“还没写进工程的内容”会丢，
// 要防的只是把他此刻正在打字的那个声明换掉。
//
// IDE 没有“正在打字”的标志，也不记录修改的时间，只能这样判断：
//   1. 撤销记录里，光标处的那一步是不是用户改的。ELinker 在自己的每一步里留了记号，所以分得清。
//   2. 和上次看到时相比，他有没有新动作。一直没有，满 kPause 就算停下了。

constexpr ULONGLONG kPause = 5000;  // 毫秒

// 撤销记录由一条条记录组成：2 字节类型、4 字节长度、内容。撤销和重做时，IDE 跳过不认识的类型。
constexpr std::size_t kRecordHead = 6;
constexpr std::uint16_t kStepBegin = 1;
constexpr std::uint16_t kStepEnd = 2;
constexpr std::uint16_t kInsertStatement = 101;
constexpr std::uint16_t kInsertVar = 306;

constexpr std::size_t kUndoLog = 0x0C;         // 撤销对象里已经提交的记录，后面可能有能重做的步骤
constexpr std::size_t kPendingRecords = 0x20;  // 还没提交的记录

entries::Buffer& UndoLog() {
    return Field<entries::Buffer>(entries::kUndo, kUndoLog);
}

struct Step {
    std::string_view begun;  // 开始和结束时的视图状态
    std::string_view ended;
    bool own = false;      // ELinker 写入的
    bool new_row = false;  // 多了语句或变量，例如按了回车
};

// 读出 at 处的一步，并把 at 移到它后面。没有完整的一步时返回空。
std::optional<Step> NextStep(std::string_view log, std::size_t& at) {
    Step step;
    while (at + kRecordHead <= log.size()) {
        const auto type = Field<std::uint16_t>(log.data() + at, 0);
        const auto size = Field<std::uint32_t>(log.data() + at, 2);
        at += kRecordHead;
        if (size > log.size() - at) {
            break;
        }
        const std::string_view content = log.substr(at, size);
        at += size;
        if (type == kStepBegin) {
            step = {content};
        } else if (type == kStepEnd) {
            step.ended = content;
            return step;
        }
        step.own |= type == kOwnMark;
        step.new_row |= type == kInsertStatement || type == kInsertVar;
    }
    return std::nullopt;
}

std::string View(void* editor) {
    ViewState view(editor);
    return {view.get()->data, view.get()->length};
}

// 最近一步是用户在光标所在的地方改的，或者他刚撤销了在这里改的一步。改完离开了这一行的不算。
// moved 为真时，改完以后在这一格里移动过光标，或者又去改了别的页的也算。
bool EditedHere(void* editor, bool moved = false) {
    // 视图状态：页、行、列，然后是 4 字节的选择起点和 4 字节的光标位置，再后面是选中的行。
    constexpr std::size_t kPosition = 8;
    constexpr std::size_t kPage = 5;  // 1 字节类型，4 字节编号
    const std::string view = View(editor);
    if (Field<std::uint32_t>(editor, kSelectionBytes) != 0 || view.size() < kPosition) {
        return false;
    }
    const std::string_view cell = std::string_view(view).substr(0, view.size() - kPosition);
    const auto is_here = [&](std::string_view state) { return moved ? state.starts_with(cell) : state == view; };
    const auto by_user = [&](const Step& step) {
        return !step.own && (step.new_row || (step.begun.starts_with(cell) && step.ended.starts_with(cell)));
    };
    const std::string_view log(UndoLog().data, UndoLog().length);
    const auto position = static_cast<std::size_t>(std::max(UndoPosition(), 0));
    std::size_t at = 0;
    bool here = false;
    while (at < position) {
        const std::optional<Step> done = NextStep(log, at);
        if (!done) {
            return false;
        }
        if (moved ? done->ended.starts_with(cell.substr(0, kPage)) : at == position) {
            here = is_here(done->ended) && by_user(*done);
        }
    }
    const std::optional<Step> undone = here ? std::nullopt : NextStep(log, at);
    return here || (undone && is_here(undone->begun) && by_user(*undone));
}

struct Typing {
    std::string state;    // 上次看到用户在打字时的样子
    ULONGLONG since = 0;  // 从什么时候起没有新动作
};
Typing g_typing;

// 用户打字、撤销或移动光标，这个值就会变。
std::string TypingState(void* editor) {
    return std::to_string(UndoPosition()) + ' ' + View(editor) + RowTextOf(editor, Field<int>(editor, kCaretRow));
}

// 用户是不是正在 editor 里打字。切换到别的程序以后不算，否则他改完一行就让 AI 接着改时会被拒绝。
bool IsTyping(void* editor) {
    const HWND window = WindowOf(editor);
    if (!window || GetFocus() != window) {
        return false;
    }
    if (const HIMC context = ImmGetContext(window)) {
        const LONG composing = ImmGetCompositionStringW(context, GCS_COMPSTR, nullptr, 0);
        ImmReleaseContext(window, context);
        if (composing > 0) {  // 输入法里有还没上屏的字
            g_typing = {TypingState(editor), GetTickCount64()};
            return true;
        }
    }
    std::string state = TypingState(editor);
    if (state != g_typing.state) {
        if (!EditedHere(editor)) {
            return false;
        }
        g_typing = {std::move(state), GetTickCount64()};
    }
    return GetTickCount64() - g_typing.since < kPause;
}

// 用户在各个打开着的页里最近打的字，还是原文的一条语句。
std::map<void*, std::string> g_unfinished;

// 我们写入以后就看不出光标所在的行是谁打的了，所以每次写入之前记下。
void NoteUnfinished() {
    const std::span<void* const> editors = OpenEditors();
    std::erase_if(g_unfinished, [&](const auto& each) { return std::ranges::find(editors, each.first) == editors.end(); });
    for (void* const editor : editors) {
        if (std::optional<LooseRow> row = LooseAt(editor, Field<int>(editor, kCaretRow)); row && EditedHere(editor, true)) {
            g_unfinished[editor] = std::move(row->text);
        }
    }
}

// 各个打开着的页里，光标还停在上面、用户没写完的语句。AI 写的不算。written 是刚写入的页，它的光标还没放回去，应该在第 row 行。
std::vector<std::pair<std::uint32_t, int>> UnfinishedRows(const void* written = nullptr, int row = 0) {
    std::vector<std::pair<std::uint32_t, int>> places;
    for (const auto& [editor, text] : g_unfinished) {
        const std::optional<LooseRow> now = LooseAt(editor, editor == written ? row : Field<int>(editor, kCaretRow));
        if (now && now->text == text) {
            places.push_back(now->place);
        }
    }
    return places;
}

bool Overlaps(const Slots& slots, Range range, int row) {
    return range.end > range.begin && row >= slots[range.begin].row &&
           row < slots[range.end - 1].row + slots[range.end - 1].rows;
}

constexpr std::uintptr_t kUndoLimit = 0x675544;  // 撤销记录的上限，字节，来自 IDE 的设置。不大于 0 表示不限制

// 和 IDE 提交时做的一样（0x50C079）：超过上限就从头部丢掉整步，最近一步总是留着。
void TrimUndoLog(int limit) {
    entries::Buffer& log = UndoLog();
    const int size = static_cast<int>(log.length);
    if (limit <= 0 || size <= limit || UndoPosition() != size || ChangedEntry() != 0) {
        return;
    }
    int cut = 0;
    for (int at = 0; at < size && cut < size - limit; at += static_cast<int>(kRecordHead) + Field<int>(log.data + at, 2)) {
        if (Field<std::uint16_t>(log.data + at, 0) == kStepBegin) {
            cut = at;
        }
    }
    if (cut > 0) {
        RemoveBytes(&log, 0, cut);
        At<int>(kUndoPosition) = static_cast<int>(log.length);
        Field<int>(kProject, kForceModified) = 1;  // 存盘时的位置已经对不上了
    }
}

}  // namespace

UndoPoint::UndoPoint()
    : limit_(std::exchange(At<int>(kUndoLimit), 0)), position_(UndoPosition()), forced_(Field<int>(kProject, kForceModified)) {
    guard::Run([this] {
        const entries::Buffer& log = UndoLog();
        redo_ = std::string_view(log.data, log.length).substr(static_cast<std::size_t>(position_));
        void* const current = At<void*>(kCurrentEditor);
        typing_ = current && IsTyping(current) ? current : nullptr;
        NoteUnfinished();
    });
}

UndoPoint::~UndoPoint() {
    At<int>(kUndoLimit) = limit_;
    guard::Run([this] {
        if (UndoPosition() > position_) {
            TrimUndoLog(limit_);
        }
        // 我们改了别处，用户没有新动作，不要因此当成他停下了。
        if (typing_ && typing_ == At<void*>(kCurrentEditor)) {
            g_typing.state = TypingState(typing_);
        }
    });
}

void UndoPoint::Return() {
    const bool midway = At<int>(kUndoTransaction) != -1;  // 中途出错
    if (midway) {  // 先提交，已经做了的才能撤销
        entries::CommitUndo(entries::kUndo, nullptr);
    }
    while (UndoPosition() > position_) {
        const int before = UndoPosition();
        entries::StepUndo(kHost, 1, 1);
        UndoLog().length = static_cast<std::uint32_t>(UndoPosition());
        if (UndoPosition() >= before) {
            break;  // IDE 不肯撤销，调用者核对内容时会发现
        }
    }
    if (UndoPosition() == position_) {
        UndoLog().length = static_cast<std::uint32_t>(position_);  // 什么都没提交时，能重做的还在里面
        entries::AppendBuffer(&UndoLog(), redo_.data(), static_cast<int>(redo_.size()));
        Field<int>(kProject, kForceModified) = forced_;
    }
    if (midway) {
        // IDE 换语句的数据时，先换数据，再改行、引用的位置表。在这中间出错，撤销只还原数据，位置表就不完整了。
        const Table subs(Part(kSubs));
        for (std::uint32_t i = 0; i < subs.count; ++i) {
            entries::RebuildIndexes(subs.object(i), -1);
        }
    }
}

void UndoPoint::Crashed(const char* action, DWORD code, FunctionRef<bool()> same, FunctionRef<void()> put_back) {
    ClearBusyFlags();
    bool restored = false;
    const bool returned = guard::Run([&] { Return(); }) == 0;
    const bool complete = guard::Run([&] { put_back(); }) == 0;
    guard::Run([&] { restored = same() && returned && complete; });
    try {
        Fail(action, code, !restored);
    } catch (const Error& error) {
        throw Error(error.reason, std::string(error.what()) + (restored ? "。已经恢复原状，没有修改"
                                                                        : "。没能恢复原来的内容，请让用户检查，必要时用备份恢复"));
    }
}

void BeginOwnStep(entries::Buffer* view) {
    entries::BeginUndo(entries::kUndo, view);
    constexpr char kMark[kRecordHead] = {kOwnMark & 0xFF, kOwnMark >> 8};
    entries::AppendBuffer(&Field<entries::Buffer>(entries::kUndo, kPendingRecords), kMark, sizeof(kMark));
}

std::string RowText(void* editor, int row) {
    return RowTextOf(editor, row);
}

namespace {

constexpr std::uint32_t kNoBaseClass = 0xFFFFFFFF;  // 默认基类（<对象>）
constexpr std::size_t kAssemblyFlags = 0x08;        // 程序集/类标志，位 0 为公开（仅类有效）
constexpr std::size_t kAssemblyBase = 0x44;         // 基类编号，0 为普通程序集，非 0 为类

bool SameGbkName(std::string_view a, std::string_view b) {
    return names::Fold(a) == names::Fold(b);
}

// 从 GBK 页文本首行（IDE 输出的“.程序集 名称, 基类, ...”）里取出基类这一格。
std::string BaseFromHead(std::string_view gbk) {
    std::string_view line = gbk.substr(0, gbk.find('\n'));
    if (line.ends_with('\r')) {
        line.remove_suffix(1);
    }
    const std::size_t first = line.find(',');
    if (first == std::string_view::npos) {
        return {};
    }
    line.remove_prefix(first + 1);
    line = line.substr(0, line.find(','));
    const std::size_t begin = line.find_first_not_of(' ');
    return begin == std::string_view::npos ? std::string() : std::string(line.substr(begin, line.find_last_not_of(' ') - begin + 1));
}

// 把 GBK 文本里“.程序集 ”那一行换成 line（不含换行）。
void ReplaceAssemblyHead(std::string& gbk, std::string_view line) {
    static const std::string kPrefix = ToGbk(L".程序集 ");
    std::size_t at = 0;
    while (at < gbk.size()) {
        const std::size_t end = gbk.find('\n', at);
        const std::size_t len = (end == std::string::npos ? gbk.size() : end) - at;
        std::string_view current(gbk.data() + at, len);
        const bool cr = current.ends_with('\r');
        if (cr) {
            current.remove_suffix(1);
        }
        if (current.starts_with(kPrefix)) {
            gbk.replace(at, len - (cr ? 1 : 0), line);
            return;
        }
        if (end == std::string::npos) {
            return;
        }
        at = end + 1;
    }
}

bool ValidateHead(PageId id, const HeadChange& head, std::string_view self_name_override, std::uint32_t& base_id,
                  std::string& resolved_base, std::string& problem) {
    base_id = kNoBaseClass;
    resolved_base.clear();
    if (head.empty()) {
        return true;
    }
    if (id.type != PageType::kCode) {
        problem = "只有程序集和类有“.程序集”行";
        return false;
    }
    const void* const assembly = Table(Part(kAssemblies)).find(id.object);
    if (!assembly) {
        problem = "找不到这一页，它可能已经被删除，请重新列出页";
        return false;
    }
    const bool is_class = Field<std::uint32_t>(assembly, kAssemblyBase) != 0;
    const char* const kind = Field<std::uint32_t>(assembly, 0x40) != 0 ? "窗口程序集" : "普通程序集";
    if (head.change_base && !is_class) {
        problem = std::string(kind) + "不能设置基类，只有类才有基类";
        return false;
    }
    if (head.change_public && !is_class) {
        problem = std::string(kind) + "不能设为公开，只有类可以";
        return false;
    }
    if (head.change_base) {
        const std::string_view self_name = self_name_override.empty() ? Text(assembly, 0) : self_name_override;
        return ResolveBaseClass(id.object, self_name, head.base, base_id, resolved_base, problem);
    }
    return true;
}

void ApplyHead(void* assembly, std::uint32_t id, const HeadChange& head, std::uint32_t base_id) {
    if (head.change_base) {
        entries::SetBaseClass(assembly, id, base_id);
    }
    if (head.change_public) {
        const bool was_public = (Field<std::uint32_t>(assembly, kAssemblyFlags) & 1u) != 0;
        if (was_public != head.is_public) {
            if (At<int>(kUndoTransaction) != -1) {
#pragma pack(push, 1)
                struct TogglePublic {
                    std::uint16_t type;
                    std::uint32_t size;
                    std::uint32_t cell;
                    std::uint32_t id;
                };
#pragma pack(pop)
                static_assert(sizeof(TogglePublic) == 14);
                constexpr std::uint16_t kUndoToggleClassPublic = 214;
                constexpr std::uint32_t kClassPublicCell = 583;
                const TogglePublic record{kUndoToggleClassPublic, 8, kClassPublicCell, id};
                if (!entries::AppendBuffer(&Field<entries::Buffer>(entries::kUndo, kPendingRecords), &record, sizeof(record))) {
                    return;
                }
            }
            Field<std::uint32_t>(assembly, kAssemblyFlags) ^= 1u;
        }
    }
    if (head.change_remark) {
        constexpr int kAssemblyRemarkCell = 581;
        void* text = nullptr;
        entries::InitString(&text, head.remark.c_str());
        guard::Finally([&] { entries::SetObjectName(kAssemblyRemarkCell, assembly, id, &text); },
                       [&] { entries::FreeString(&text); });
    }
}

// 类的基类设上以后，把本类里还没检查过的语句、以及别页里用到新继承方法的语句一起绑定。
void CollectInheritedBindings(std::uint32_t class_id, std::uint32_t base_id, BindRequest& names) {
    const Table subs(Part(kSubs));
    for (std::uint32_t i = 0; i < subs.count; ++i) {
        if (Field<std::uint32_t>(subs.object(i), 0x0C) == class_id &&
            std::ranges::none_of(names.code, [&](const NewCode& each) { return each.sub == subs.ids[i]; })) {
            names.code.push_back({subs.ids[i], {}});
        }
    }
    const Table assemblies(Part(kAssemblies));
    std::set<std::uint32_t> ancestors;
    std::set<std::uint32_t> inherited_subs;
    for (std::uint32_t cur = base_id; cur && cur != kNoBaseClass && ancestors.size() < 32 && ancestors.insert(cur).second;) {
        const void* const obj = assemblies.find(cur);
        if (!obj) {
            break;
        }
        const auto count = Field<std::uint32_t>(obj, 0x3C) / 4;
        const auto* const ids = count ? Field<const std::uint32_t*>(obj, 0x34) : nullptr;
        for (std::uint32_t i = 0; i < count; ++i) {
            inherited_subs.insert(ids[i]);
        }
        cur = Field<std::uint32_t>(obj, kAssemblyBase);
    }
    constexpr std::uint32_t kSubPublic = 8;
    for (std::uint32_t i = 0; i < subs.count; ++i) {
        const void* const sub = subs.object(i);
        if ((ancestors.contains(Field<std::uint32_t>(sub, 0x0C)) || inherited_subs.contains(subs.ids[i])) &&
            (Field<std::uint32_t>(sub, 0x10) & kSubPublic)) {
            if (const std::string_view name = Text(sub, 0); !name.empty()) {
                names.declared.emplace_back(name);
            }
        }
    }
}

// bind 为假时，新写的语句都留着原文。
WriteResult Write(PageId id, const std::string& expected, const PageChange& change, const std::string& requested, bool bind) {
    CheckWritable();
    if (const std::uintptr_t address = ChangedEntry()) {
        char message[120];
        std::snprintf(message, sizeof(message), "内部入口 0x%08X 和预期不同，可能被其他插件改过，不能修改代码", static_cast<unsigned>(address));
        throw Error(Reason::kDisabled, message);
    }
    std::string wanted = code_text::MoveBlanks(requested, change.moved);
    WriteResult result{false, {}, {}};
    std::string problem;
    Reason reason = Reason::kUnsupported;
    bool touched = false;
    bool misread = false;  // 检查语句以后，内容和检查前不是一回事
    UndoPoint point;
    const ExactNames exact;
    const auto unchanged = [&] {
        std::string text;
        return FormatPage(id, text) && text == expected;
    };
    // 出错时在下面的 Run 外面用。访问违规时析构函数不执行，所以这些也放在外面。
    std::optional<PauseDrawing> pause;
    std::optional<Position> original;  // 用户的光标、选区和滚动位置。页没有打开时为空
    void* shown = nullptr;             // 打开着的编辑器
    Folds folded;                      // 改动以前的折叠标志，不包括 strays
    // 前面没有开始的结束标志，IDE 不当作折叠，可是按行找子程序时（0x4F0310）会越过它后面的几个，改动就落错地方。所以改的时候先去掉。
    Folds strays;
    const auto put_back = [&] {
        PutFolds(folded);
        TakeFolds(strays);
        entries::RefreshEditors(kHost, 0, nullptr, 0, 0);
        if (original) {
            entries::ClearSelection(shown, nullptr, 1, 0);
            original->Restore();
        }
        PutFolds(strays);
    };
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
        std::uint32_t resolved_base_id = kNoBaseClass;
        std::string resolved_base_name;
        if (!ValidateHead(id, change.head, {}, resolved_base_id, resolved_base_name, problem)) {
            return;
        }
        void* const assembly = id.type == PageType::kCode ? Table(Part(kAssemblies)).find(id.object) : nullptr;
        std::string expected_head;
        if (assembly && !change.head.empty()) {
            const bool was_public =
                Field<std::uint32_t>(assembly, kAssemblyBase) != 0 && (Field<std::uint32_t>(assembly, kAssemblyFlags) & 1u) != 0;
            const std::string head_base = change.head.change_base ? resolved_base_name : BaseFromHead(expected);
            const bool head_public = change.head.change_public ? change.head.is_public : was_public;
            const std::string head_remark = change.head.change_remark ? change.head.remark : std::string(Text(assembly, 0x04));
            expected_head = code_text::FormatAssemblyHead(Text(assembly, 0), head_base, head_public, head_remark, true);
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
        if (problem.empty()) {
            problem = blocks.SetByAddress(change.blocks.by_address);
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
        std::vector<SubChange> subs = change.blocks.subs;
        OldSubs old;
        std::vector<SubStep> steps;
        const std::vector<std::uint32_t> flags = FoldsOf(slots);
        std::vector<std::uint32_t> kept;
        const auto slots_of = [&](const SubStep& step) {
            return Range{range->begin + step.removed.begin, range->begin + step.removed.end};
        };
        if (id.type == PageType::kCode && !change.blocks.empty()) {
            steps = PlanSteps(change.blocks, subs, slots, range->begin, expected, wanted, blocks, old, problem);
            for (const SubStep& step : steps) {
                if (problem.empty()) {
                    problem = CheckFolded(slots, flags, slots_of(step));
                }
            }
            if (problem.empty()) {
                kept = KeptFolds(slots, flags, *range, subs, blocks);
            }
            if (!problem.empty()) {
                return;
            }
        }

        void* const current = At<void*>(kCurrentEditor);
        if (const int row = Field<int>(editor, kCaretRow);
            point.typing() && current == editor &&
            ((!change.head.empty() && row < 2) ||
             Overlaps(var_slots, *var_range, row) ||
             (id.type == PageType::kCode
                  ? std::ranges::any_of(steps, [&](const SubStep& step) { return Overlaps(slots, slots_of(step), row); })
                  : Overlaps(slots, *range, row)))) {
            reason = Reason::kBusy;
            problem = "用户正在编辑要修改的这一处，没有修改。他停下 " + std::to_string(kPause / 1000) + " 秒后就能改，请过几秒再试";
            return;
        }

        const std::vector<Declared> declared = DeclaredIn(id);
        BindRequest names;
        const int before_undo = At<int>(kUndoPosition);
        touched = true;
        pause.emplace(editor);
        Position position(editor);
        if (!page.hidden()) {
            shown = editor;
            original.emplace(position);
        }
        for (const int i : folds::Strays(flags)) {
            strays.emplace_back(slots[static_cast<std::size_t>(i)].id, folds::kEnd);
        }
        TakeFolds(strays);
        folded = FoldedIn(slots);
        {
            ViewState view(editor);
            BeginOwnStep(view.get());
        }
        entries::ClearSelection(editor, nullptr, 1, 0);
        // 对照改动前后的行，好让用户的光标留在原来的那一行。
        const auto follow = [&](int first, int removed, auto keys, auto count, auto work) {
            const bool within = !page.hidden() && position.Within(first, removed);
            const RowKeys before = within ? keys(first, removed) : RowKeys();
            work();
            if (within) {
                position.Follow(first, before, keys(first, count()));
            } else {
                position.Shift(first, removed, count());
            }
        };
        const auto row_texts = [&](int first, int count) {
            RowKeys texts;
            for (int row = first; row < first + count; ++row) {
                texts.push_back(RowTextOf(editor, row));
            }
            return texts;
        };
        const auto apply = [&](const Slots& before, Range part, int empty_row, auto work) {
            const int rows = RowCount(editor);
            const int first = part.begin < static_cast<int>(before.size()) ? before[part.begin].row : EndRow(before, empty_row);
            const int removed = part.end > part.begin ? before[part.end - 1].row + before[part.end - 1].rows - first : 0;
            follow(first, removed, row_texts, [&] { return removed + RowCount(editor) - rows; }, work);
        };
        if (assembly && !change.head.empty()) {
            ApplyHead(assembly, id.object, change.head, resolved_base_id);
            ReplaceAssemblyHead(wanted, expected_head);
            RefreshEditor(editor, 1, 0);
            entries::MarkTreeChanged(kHost);
        }
        if (!change.vars.empty()) {
            apply(var_slots, *var_range, kEmptyTableHead,
                  [&] { ChangeVars(editor, var_slots, *var_range, kTableHead, change.vars.added > 0, vars); });
            slots = BlockSlots(id, editor);  // 后面的行号变了
        }
        std::string unchecked;
        // 没有要屏蔽的语句时什么都不做。前面的改动会让行号变化，所以重新数一遍。
        const auto mask = [&](int index, const Composed& code) {
            if (code.unmasked.empty() || !unchecked.empty()) {
                return;
            }
            // 屏蔽要选中那一行，所以它不能折叠着。别的也要展开：IDE 的 0x511B50 遇到子程序包的开头会一直数到页尾，包后面的什么也不屏蔽。
            // 中途出错时由 put_back 放回去。
            const Folds now = FoldedIn(BlockSlots(id, editor));
            if (!now.empty()) {
                TakeFolds(now);
                RefreshEditor(editor, 0, 0);
            }
            unchecked = MaskFlows(editor, BlockSlots(id, editor)[static_cast<std::size_t>(index)], code.unmasked);
            if (!now.empty()) {
                PutFolds(now);
                RefreshEditor(editor, 0, 0);
            }
        };
        // 从后往前改，前面的行号和下标就一直有效。
        for (auto step = steps.rbegin(); step != steps.rend(); ++step) {
            const Range part = slots_of(*step);
            if (step->code) {
                const Slot& slot = slots[static_cast<std::size_t>(part.begin)];
                if (slot.folded) {  // 占的行不变
                    position.Deselect(slot.row, slot.rows);
                    ReplaceCode(slot, step->code->code);
                } else {
                    const int rows = CodeRows(slot.sub);
                    follow(slot.row + slot.rows - rows, rows, [&](int, int) { return CodeKeys(slot.sub); },
                           [&] { return CodeRows(slot.sub); }, [&] { ReplaceCode(slot, step->code->code); });
                }
                if (!step->code->fresh.empty() && step->code->unmasked.empty()) {
                    names.code.push_back({slot.id, step->code->fresh});
                } else if (!step->code->fresh.empty()) {
                    names.code.push_back({slot.id, {}});  // 屏蔽以后位置会变
                }
                RefreshEditor(editor, 1, 0);
                mask(part.begin, *step->code);
                continue;
            }
            for (int i = part.begin; i < part.end; ++i) {
                if (const Slot& slot = slots[static_cast<std::size_t>(i)]; slot.folded) {
                    position.Deselect(slot.row, slot.rows);
                }
            }
            apply(slots, part, RowCount(editor), [&] {
                Package& package = step->package ? *step->package : blocks;
                for (int j = step->added.begin; j < step->added.end; ++j) {
                    FlagsOf(package.sub(step->package ? j - step->added.begin : j)) |= kept[static_cast<std::size_t>(j)];
                }
                ChangeSubs(editor, slots, part, step->added.end > step->added.begin, package);
                for (int j = step->added.begin; j < step->added.end; ++j) {
                    const int index = part.begin + j - step->added.begin;
                    const Slots now = BlockSlots(id, editor);
                    if (static_cast<std::size_t>(index) >= now.size()) {
                        break;  // IDE 没有插进去，下面核对结果时会发现
                    }
                    const Slot slot = now[static_cast<std::size_t>(index)];
                    if (kept[static_cast<std::size_t>(j)] == folds::kEnd) {
                        FlagsOf(slot.sub) &= ~folds::kEnd;
                        strays.emplace_back(slot.id, folds::kEnd);
                    }
                    const std::optional<Composed> code =
                        Compose(CodeOf(slot.sub), subs[static_cast<std::size_t>(j)].lines, old, slot);
                    if (code) {  // 对不上时不用管，下面核对结果时会发现
                        ReplaceCode(slot, code->code);
                        mask(index, *code);
                        names.code.push_back({slot.id, {}});
                    }
                }
                RefreshEditor(editor, 1, 0);
            });
        }
        if (id.type != PageType::kCode && !change.blocks.empty()) {
            const bool insert = change.blocks.added > 0;
            apply(slots, *range, RowCount(editor), [&] {
                if (id.type == PageType::kGlobalVar) {
                    ChangeVars(editor, slots, *range, 1, insert, blocks);
                } else {
                    ChangeObjects(id, editor, slots, *range, insert, blocks);
                }
            });
        }
        FormatPage(id, result.text);
        result.matched = unchecked.empty() && code_text::SameCode(result.text, wanted);
        if (result.matched && bind) {
            CompareDeclared(id, declared, names);
            if (change.head.change_base && resolved_base_id != kNoBaseClass) {
                CollectInheritedBindings(id.object, resolved_base_id, names);
            }
            names.typing = TypingPage(point);
            names.carets = UnfinishedRows(editor, position.row());
            BindResult bound = BindNames(names);
            std::string text;
            if (bound.checked > 0) {
                RefreshEditor(editor, 1, 0);
                if (current && current != editor && Field<entries::PageView>(current, 0).type != static_cast<std::uint32_t>(PageType::kForm)) {
                    entries::FixCaret(current, nullptr);  // 光标所在的行可能重新排版了
                }
            }
            misread = !bound.ok || (bound.checked > 0 && !(FormatPage(id, text) && OnlyReformatted(result.text, text, bound.checked)));
            result.matched = !misread;
            result.text = bound.checked > 0 ? std::move(text) : std::move(result.text);
            result.notes = std::move(bound.notes);
        }
        entries::ClearSelection(editor, nullptr, 1, 0);
        entries::FixCaret(editor, nullptr);
        if (!page.hidden()) {
            position.Restore();
        }
        PutFolds(strays);
        {
            ViewState view(editor);
            entries::CommitUndo(entries::kUndo, view.get());
        }
        // 撤销，把用户的光标、选区和滚动位置也放回去。
        const auto go_back = [&] {
            point.Return();
            put_back();
        };
        if (!result.matched) {
            go_back();
            if (!unchanged()) {
                reason = Reason::kFailed;
                problem = "写入的结果不对，而且没能恢复原来的内容。请让用户检查这一页，必要时用备份恢复";
            } else if (!unchecked.empty()) {
                // unchecked 是按没屏蔽的写法插入的那一行“.语句”，报错要引用调用者写的“.' 语句”。
                const std::string row = GbkToUtf8(unchecked);
                const std::size_t begin = row.find_first_not_of(' ');
                const std::string quoted = begin != row.npos && row[begin] == '.' ? ".' " + row.substr(begin + 1) : row;
                problem = "不能屏蔽“" + quoted + "”，没有修改。IDE 只能屏蔽它认得的流程语句，"
                          "这一条里可能有不存在的名称或写错的地方。可以改成普通注释：去掉开头的点，它的“否则”“结束”等行也去掉";
            }
        } else if (result.text == expected) {
            // IDE 排版以后和原来一样。把这一步撤销掉，不留下什么也没变的撤销步骤。
            go_back();
            result.notes.clear();
            if (!unchanged()) {
                reason = Reason::kFailed;
                problem = "撤销没有变化的写入时内容变了。请让用户检查这一页，必要时用备份恢复";
            }
        }
        result.step_added = result.matched && At<int>(kUndoPosition) > before_undo;
        pause.reset();
    });
    if (code != 0) {
        if (touched) {
            point.Crashed("修改页", code, unchanged, put_back);
        }
        Fail("修改页", code, false);
    }
    if (!problem.empty()) {
        throw Error(reason, problem);
    }
    return misread ? Write(id, expected, change, requested, false) : result;
}

}  // namespace

bool ResolveBaseClass(std::uint32_t self_id, std::string_view self_name, std::string_view base_gbk,
                      std::uint32_t& base_id, std::string& resolved_name, std::string& problem) {
    base_id = kNoBaseClass;
    resolved_name.clear();
    if (base_gbk.empty()) {
        return true;
    }
    static const std::string kDefaultAngle = ToGbk(L"<对象>");
    static const std::string kDefaultFull = ToGbk(L"〈对象〉");
    if (base_gbk == kDefaultAngle || base_gbk == kDefaultFull) {
        problem = "默认基类不用写“" + GbkToUtf8(base_gbk) + "”，请把基类那一格留空";
        return false;
    }
    if (!self_name.empty() && SameGbkName(base_gbk, self_name)) {
        problem = "类“" + GbkToUtf8(self_name) + "”不能以自己为基类";
        return false;
    }
    const std::string target(base_gbk);
    const std::uint32_t found =
        entries::FindType(kProject, target.c_str(), self_id ? self_id : kNoBaseClass, 1, 0, 1);
    const Table assemblies(Part(kAssemblies));
    const void* const object = found ? assemblies.find(found) : nullptr;
    if (!object || Field<std::uint32_t>(object, kAssemblyBase) == 0) {
        for (std::uint32_t i = 0; i < assemblies.count; ++i) {
            if (assemblies.ids[i] != self_id && SameGbkName(Text(assemblies.object(i), 0), base_gbk) &&
                Field<std::uint32_t>(assemblies.object(i), kAssemblyBase) == 0) {
                problem = "“" + GbkToUtf8(Text(assemblies.object(i), 0)) + "”是程序集，不是类，不能作为基类";
                return false;
            }
        }
        problem = "找不到名为“" + GbkToUtf8(base_gbk) + "”的类，不能设为基类。基类必须是当前工程或已导入模块里的类";
        return false;
    }
    std::set<std::uint32_t> visited;
    for (std::uint32_t cur = found; cur && cur != kNoBaseClass;) {
        if (self_id != 0 && cur == self_id) {
            problem = "不能把“" + GbkToUtf8(Text(object, 0)) + "”设为“" + GbkToUtf8(self_name) + "”的基类，会形成循环继承";
            return false;
        }
        if (!visited.insert(cur).second) {
            problem = "类“" + GbkToUtf8(Text(object, 0)) + "”的继承链里已经有循环继承，不能设为基类";
            return false;
        }
        const void* const node = assemblies.find(cur);
        cur = node ? Field<std::uint32_t>(node, kAssemblyBase) : 0;
    }
    base_id = found;
    resolved_name = std::string(Text(object, 0));
    return true;
}

std::string CheckPageHead(PageId id, const HeadChange& head, std::string_view self_name) {
    if (head.empty()) {
        return {};
    }
    CheckAccess();
    std::string problem;
    std::uint32_t base_id = kNoBaseClass;
    std::string resolved;
    Protect("检查程序集头", [&] { ValidateHead(id, head, self_name, base_id, resolved, problem); });
    return problem;
}

std::string CheckNewClassBase(std::string_view self_name, std::string_view base_gbk) {
    if (base_gbk.empty()) {
        return {};
    }
    CheckAccess();
    std::string problem;
    std::uint32_t base_id = kNoBaseClass;
    std::string resolved;
    Protect("检查基类", [&] { ResolveBaseClass(0, self_name, base_gbk, base_id, resolved, problem); });
    return problem;
}

WriteResult WritePage(PageId id, const std::string& expected, const PageChange& change, const std::string& requested) {
    return Write(id, expected, change, requested, true);
}

WriteResult CheckNewPage(PageId id, const std::string& text) {
    WriteResult result{true, text, {}};
    if (ChangedEntry() != 0) {
        return result;  // 留着原文
    }
    bool same = true;
    bool touched = false;
    const int position = UndoPosition();
    UndoPoint point;
    const ExactNames exact;
    const auto unchanged = [&] {
        std::string now;
        return FormatPage(id, now) && now == text;
    };
    const DWORD code = guard::Run([&] {
        BindRequest names;
        CompareDeclared(id, {}, names);
        names.typing = TypingPage(point);
        names.carets = UnfinishedRows();
        for (const std::uint32_t sub : names.added) {
            names.code.push_back({sub, {}});
        }
        if (id.type == PageType::kCode) {
            if (const void* const assembly = Table(Part(kAssemblies)).find(id.object)) {
                if (const std::uint32_t base = Field<std::uint32_t>(assembly, kAssemblyBase); base && base != kNoBaseClass) {
                    CollectInheritedBindings(id.object, base, names);
                }
            }
        }
        touched = true;
        BeginOwnStep(nullptr);
        BindResult bound = BindNames(names);
        entries::RefreshEditors(kHost, 0, nullptr, 0, 0);
        entries::CommitUndo(entries::kUndo, nullptr);
        if (!bound.ok || !FormatPage(id, result.text) || !OnlyReformatted(text, result.text, bound.checked)) {
            point.Return();
            same = unchanged();
            result.text = text;
        } else {
            result.notes = std::move(bound.notes);
        }
    });
    if (code != 0) {
        if (touched) {
            point.Crashed("检查新页的语句", code, unchanged);
        }
        Fail("检查新页的语句", code, false);
    }
    if (!same) {
        throw Error(Reason::kFailed, "检查新页的语句以后，没能恢复原来的内容。请让用户检查这一页，必要时用备份恢复");
    }
    if (UndoPosition() > position) {
        JoinLastSteps();
    }
    return result;
}

void RestoreBlankLines(entries::Package& package, const std::string& source) {
    const Table subs(&Field<std::byte>(&package, kSubs));
    const std::vector<std::vector<code_text::BodyLine>> bodies = code_text::Bodies(source, true);
    if (bodies.size() != subs.count || ChangedEntry() != 0) {
        return;  // 调用者核对结果时会发现
    }
    for (std::uint32_t i = 0; i < subs.count; ++i) {
        std::vector<CodeLine> lines;
        for (const code_text::BodyLine& line : bodies[i]) {
            lines.push_back({-1, -1, line.text.empty(), false});
        }
        void* const sub = subs.object(i);
        if (const std::optional<Composed> code = Compose(CodeOf(sub), lines, {}, Slot{})) {
            auto& buffer = Field<entries::Buffer>(sub, kCode);
            entries::FreeBuffer(&buffer);
            entries::AppendBuffer(&buffer, code->code.data(), static_cast<int>(code->code.size()));
            entries::RebuildIndexes(sub, -1);
        } else if (!IsSound(CodeOf(sub))) {
            // IDE 自己解析出来的也是坏的，不能放进工程。换成一条空语句，核对时内容不同，就会撤销。
            auto& buffer = Field<entries::Buffer>(sub, kCode);
            entries::FreeBuffer(&buffer);
            entries::AppendBuffer(&buffer, kBlankStatement, static_cast<int>(sizeof(kBlankStatement)));
            entries::RebuildIndexes(sub, -1);
        }
    }
}

}  // namespace project
