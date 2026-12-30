#include "ide/record_store.h"

#include <algorithm>
#include <cstdio>
#include <iterator>
#include <string_view>
#include <utility>

#include "ide/access.h"
#include "ide/entries.h"
#include "ide/page_writer.h"

namespace project {

using namespace access;
using Reason = Error::Reason;

namespace {

// ---------------------------------------------------------------- 内部入口

// 记录集合。数据是 count 个编号、count 个偏移，然后是各条记录：4 字节长度和内容。
struct Collection {
    void* vtable;
    int count;
    entries::Buffer data;
    void* project;
};
static_assert(sizeof(Collection) == 0x20);

void* const kCollectionVtable = reinterpret_cast<void*>(ide_version::Moved(0x5F7B8C));

// 把“将要插入”“将要删除”记入撤销。
const auto RecordInsertion =
    reinterpret_cast<void(__thiscall*)(void* host, int opcode, int index, const Collection*, int first, int count)>(ide_version::Moved(0x50F370));
const auto RecordRemoval =
    reinterpret_cast<void(__thiscall*)(void* host, void* project, PageType type, std::uint32_t id)>(ide_version::Moved(0x50E210));
// 把 source 的 count 条记录插到 index 前面，编号不变。
const auto InsertRecords =
    reinterpret_cast<void(__thiscall*)(Collection*, int index, const Collection* source, int first, int count)>(ide_version::Moved(0x4E7220));
const auto RemoveRecords = reinterpret_cast<void(__thiscall*)(Collection*, int first, int last)>(ide_version::Moved(0x4E6D80));
// 让打开着的页重算布局并重画，代码页里显示的常量名称也会更新。
const auto RefreshEditors = reinterpret_cast<void(__thiscall*)(void* host, int, void*, int, int)>(ide_version::Moved(0x4097E0));

constexpr int kInsertOpcode = 0x133;
const std::size_t kIdCounter = ide_version::ProjectField(0x1F0);  // 工程里已经用掉的编号

struct Signature {
    std::uintptr_t address;
    std::string_view bytes;
    std::string_view mask;  // ? 的位置是绝对地址或跳转距离，不比较
};

// 防止入口被别的插件改过。第一次用到时 Enable 已经核对过，这里防的是后来才改的。
const Signature kSignatures[] = {
    {0x50F370, {"\x64\xA1\x00\x00\x00\x00\x6A\xFF\x68\x00\x00\x00\x00\x50\xA1\x5C\x62\x67\x00", 19}, "xxxxxxxxx????xxxxxx"},
    {0x50E210, {"\x64\xA1\x00\x00\x00\x00\x6A\xFF\x68\x00\x00\x00\x00\x50\xA1\x5C\x62\x67\x00", 19}, "xxxxxxxxx????xxxxxx"},
    {0x4E7220, {"\x83\xEC\x08\x53\x55\x56\x57\x8B\x7C\x24\x28\x8B\xE9\x85\xFF", 15}, "xxxxxxxxxxxxxxx"},
    {0x4E6D80, {"\x83\xEC\x14\x53\x8B\x5C\x24\x1C\x55\x56\x8B\x71\x04\x57\x3B\xDE", 16}, "xxxxxxxxxxxxxxxx"},
    {0x4097E0, {"\x83\xEC\x08\x8B\x81\x58\x04\x00\x00\x53\x48\x57\x8B\x7C\x24\x14", 16}, "xxxxxxxxxxxxxxxx"},
};

void CheckSignatures() {
    for (const Signature& signature : kSignatures) {
        const bool moved = ide_version::Current() != ide_version::Id::k595;
        const bool changed = moved && !entries::Unchanged(signature.address);  // 上面的机器码是 5.95 的
        const auto* code = reinterpret_cast<const char*>(signature.address);
        for (std::size_t i = 0; i < signature.bytes.size(); ++i) {
            if (moved ? changed : signature.mask[i] == 'x' && code[i] != signature.bytes[i]) {
                char message[140];
                std::snprintf(message, sizeof(message), "内部入口 0x%08X 和预期不同，可能被其他插件改过，不能修改常量和资源",
                              static_cast<unsigned>(signature.address));
                throw Error(Reason::kDisabled, message);
            }
        }
    }
}

// ---------------------------------------------------------------- 读取

Collection& Records() {
    return *static_cast<Collection*>(Part(kConstants));
}

std::uint32_t IdAt(int index) {
    return Field<std::uint32_t>(Records().data.data, static_cast<std::size_t>(index) * 4);
}

std::string_view ContentAt(int index) {
    const Collection& records = Records();
    const auto count = static_cast<std::size_t>(records.count);
    const char* record = records.data.data + 8 * count +
                         Field<std::uint32_t>(records.data.data, (count + static_cast<std::size_t>(index)) * 4);
    return {record + 4, Field<std::uint32_t>(record, 0)};
}

bool IsType(std::uint32_t id, PageType type) {
    return id >> 28 == static_cast<std::uint32_t>(type) - 5;
}

int IndexOf(std::uint32_t id) {
    for (int i = 0; i < Records().count; ++i) {
        if (IdAt(i) == id) {
            return i;
        }
    }
    return -1;
}

// ---------------------------------------------------------------- 修改

// 和 IDE 自己分配编号的规则一样：高 8 位说明种类，低 24 位是不断增加的序号。
std::uint32_t NewId(PageType type) {
    auto& counter = Field<std::uint32_t>(kProject, kIdCounter);
    if (counter == 0xFFFFFF) {
        counter = 0xFFFF;
    }
    ++counter;
    return ((static_cast<std::uint32_t>(type) - 5) << 28 | 0x08000000) | counter;
}

bool Insert(int index, std::uint32_t id, const std::string& content) {
    const std::uint32_t head[] = {id, 0, static_cast<std::uint32_t>(content.size())};
    Collection source{kCollectionVtable, 1, {}, kProject};
    entries::InitBuffer(&source.data);
    const bool ready = entries::AppendBuffer(&source.data, head, sizeof(head)) &&
                       entries::AppendBuffer(&source.data, content.data(), static_cast<int>(content.size()));
    if (ready) {
        RecordInsertion(kHost, kInsertOpcode, index, &source, 0, 1);
        InsertRecords(&Records(), index, &source, 0, 1);
    }
    entries::FreeBuffer(&source.data);
    return ready;
}

void Remove(int index, PageType type) {
    RecordRemoval(kHost, kProject, type, IdAt(index));
    RemoveRecords(&Records(), index, index);
}

// 常量、图片和声音合计的上限。实测合计 192 MB 还能保存工程，224 MB 时 IDE 一保存就弹框，随后退出，没保存的内容全部丢失。
constexpr std::size_t kLargestTotal = 128 << 20;

bool TooLarge(const std::vector<RecordChange>& changes) {
    std::size_t before = 0;
    std::size_t after = 0;
    for (const RecordChange& change : changes) {
        before += change.expected.size();
        after += change.content.size();
    }
    return after > before && Records().data.length + (after - before) > kLargestTotal;  // 变小的总是允许
}

// IDE 分配不到内存时不报错，会留下残缺的集合，所以先确认这几块内存都能分配到。
bool HasMemory(const std::vector<RecordChange>& changes) {
    std::size_t moved = 0x10000;
    for (const RecordChange& change : changes) {
        moved += change.expected.size() + change.content.size() + 0x100;
    }
    const std::size_t sizes[] = {
        moved,                                                      // 临时集合
        moved,                                                      // 撤销事务
        moved + Records().data.length,                              // 集合本身
        moved + Field<entries::Buffer>(entries::kUndo, 0x0C).length,  // 撤销记录
    };
    void* blocks[std::size(sizes)]{};
    bool ok = true;
    for (std::size_t i = 0; i < std::size(sizes); ++i) {
        blocks[i] = HeapAlloc(GetProcessHeap(), 0, sizes[i]);
        ok = ok && blocks[i];
    }
    for (void* const block : blocks) {
        if (block) {
            HeapFree(GetProcessHeap(), 0, block);
        }
    }
    return ok;
}

// 删掉几行以后，把打开着的那一页的光标留在原来的那条记录上。
class Carets {
public:
    explicit Carets(PageType type) {
        void** const editors = At<void**>(0x675B34);
        for (int i = 0; i < At<int>(0x675B38); ++i) {
            if (Field<PageType>(editors[i], 0x3C) == type) {
                editor_ = editors[i];  // 每种只有一页
                row_ = Field<int>(editor_, kCaretRow);
            }
        }
    }
    // 从上往下第 ordinal 条显示出来的记录被删掉了，从 0 数起。第 0 行是表头。
    void Removed(int ordinal) {
        removed_ = true;
        if (ordinal + 1 < row_) {
            --row_;
        }
    }
    void Restore() const {
        if (!editor_ || !removed_) {
            return;
        }
        entries::ClearSelection(editor_, nullptr, 1, 0);
        const int column = Field<int>(editor_, kCaretColumn);
        const int position = Field<int>(editor_, kCaretPosition);
        const HWND focus = GetFocus();
        if (focus && focus == Field<HWND>(editor_, 0x1C)) {
            entries::MoveCaret(editor_, row_, column, 0, 1, 1);
        } else {
            Field<int>(editor_, kCaretRow) = row_;
        }
        Field<int>(editor_, kSelectStart) = position;
        Field<int>(editor_, kCaretPosition) = position;
        entries::FixCaret(editor_, nullptr);
    }

private:
    static constexpr std::size_t kCaretRow = 0x74;
    static constexpr std::size_t kCaretColumn = 0x78;
    static constexpr std::size_t kSelectStart = 0x7C;
    static constexpr std::size_t kCaretPosition = 0x80;
    void* editor_ = nullptr;
    int row_ = 0;
    bool removed_ = false;
};

// 模块带来的常量不显示在页里。
bool IsHidden(std::string_view content) {
    constexpr char kHidden = 4;
    return !content.empty() && content[0] & kHidden;
}

int OrdinalOf(int index, PageType type) {
    int ordinal = 0;
    for (int i = 0; i < index; ++i) {
        ordinal += IsType(IdAt(i), type) && !IsHidden(ContentAt(i));
    }
    return ordinal;
}

std::vector<std::uint32_t> AllIds() {
    std::vector<std::uint32_t> ids;
    for (int i = 0; i < Records().count; ++i) {
        ids.push_back(IdAt(i));
    }
    return ids;
}

}  // namespace

std::vector<RecordName> ListRecords() {
    CheckAccess();
    std::vector<RecordName> found;
    Protect("读取常量和资源", [&] {
        for (int i = 0; i < Records().count; ++i) {
            const std::string_view content = ContentAt(i);
            const std::string_view name = content.substr(std::min<std::size_t>(content.size(), 2));
            found.push_back({IdAt(i), static_cast<PageType>((IdAt(i) >> 28) + 5),
                             std::string(name.substr(0, name.find('\0'))), IsHidden(content)});
        }
    });
    return found;
}

std::vector<Record> ReadConstants() {
    CheckAccess();
    std::vector<Record> found;
    Protect("读取常量", [&] {
        for (int i = 0; i < Records().count; ++i) {
            if (IsType(IdAt(i), PageType::kConstant)) {
                found.push_back({IdAt(i), std::string(ContentAt(i))});
            }
        }
    });
    return found;
}

std::string ReadRecord(std::uint32_t id) {
    CheckAccess();
    std::string content;
    Protect("读取图片和声音", [&] {
        if (const int index = IndexOf(id); index >= 0) {
            content = ContentAt(index);
        }
    });
    if (content.empty()) {
        throw Error(Reason::kNotFound, "它可能刚刚被删除，请重新列出");
    }
    return content;
}

void ChangeRecords(PageType type, const std::vector<RecordChange>& changes) {
    CheckWritable();
    CheckSignatures();
    std::string problem;
    Reason reason = Reason::kUnsupported;
    bool touched = false;
    UndoPoint point;
    const std::vector<std::uint32_t> before = AllIds();
    const auto unchanged = [&] {
        return AllIds() == before && std::ranges::all_of(changes, [](const RecordChange& change) {
                   return change.id == 0 || ContentAt(IndexOf(change.id)) == change.expected;
               });
    };
    const DWORD code = guard::Run([&] {
        for (const RecordChange& change : changes) {
            if (change.id == 0) {
                continue;
            }
            const int index = IndexOf(change.id);
            if (index < 0 || !IsType(change.id, type) || ContentAt(index) != change.expected) {
                reason = Reason::kChanged;
                problem = "内容已经变了，没有修改。请重新读取";
                return;
            }
        }
        if (TooLarge(changes)) {
            problem = "图片、声音和常量合计不能超过 128 MB，再大 IDE 保存工程时会出错退出，没有修改。请先删掉不用的，或者把文件放在程序外面";
            return;
        }
        if (!HasMemory(changes)) {
            reason = Reason::kFailed;
            problem = "IDE 的内存不够，没有修改。请保存工程并重新启动易语言后再试，或者换小一点的文件";
            return;
        }

        touched = true;
        std::vector<std::uint32_t> wanted = before;
        std::vector<std::pair<std::uint32_t, const std::string*>> written;
        Carets carets(type);
        bool ok = true;
        BeginOwnStep(nullptr);
        for (const RecordChange& change : changes) {
            if (change.id == 0) {
                const std::uint32_t id = NewId(type);
                wanted.push_back(id);
                written.emplace_back(id, &change.content);
                ok = ok && Insert(Records().count, id, change.content);
                continue;
            }
            const int index = IndexOf(change.id);
            if (index < 0) {  // 同一条记录改了两次
                ok = false;
                continue;
            }
            if (change.content.empty()) {
                carets.Removed(OrdinalOf(index, type));
                std::erase(wanted, change.id);
                Remove(index, type);
            } else if (change.content != ContentAt(index)) {
                written.emplace_back(change.id, &change.content);
                Remove(index, type);
                ok = ok && Insert(index, change.id, change.content);
            }
        }
        RefreshEditors(kHost, 0, nullptr, 0, 0);
        carets.Restore();
        entries::CommitUndo(entries::kUndo, nullptr);

        ok = ok && AllIds() == wanted;
        for (const auto& [id, content] : written) {
            ok = ok && ContentAt(IndexOf(id)) == *content;
        }
        if (ok) {
            return;
        }
        point.Return();
        reason = Reason::kFailed;
        problem = unchanged() ? "IDE 没能完成修改，已经恢复原状"
                     : "修改的结果不对，而且没能恢复。请让用户检查常量、图片和声音，必要时用备份恢复";
    });
    if (code != 0) {
        if (touched) {
            point.Crashed("修改常量和资源", code, unchanged);
        }
        Fail("修改常量和资源", code, false);
    }
    if (!problem.empty()) {
        throw Error(reason, problem);
    }
}

}  // namespace project
