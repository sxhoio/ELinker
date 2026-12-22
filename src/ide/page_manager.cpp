#include "ide/page_manager.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string_view>

#include "ide/access.h"
#include "ide/code_text.h"
#include "ide/entries.h"
#include "ide/page_writer.h"
#include "text.h"

namespace project {

using namespace access;
using Reason = Error::Reason;

namespace {

// ---------------------------------------------------------------- 内部入口

// 把文本包里的程序集和子程序并入工程，并记入撤销。
const auto MergePackage =
    reinterpret_cast<void(__thiscall*)(void* host, void* project, entries::Package*, void*, int, int)>(0x4AA570);
// 让打开着的页重算布局并重画。参数是只刷新哪种页，0 表示全部。
const auto RefreshEditors = reinterpret_cast<void(__thiscall*)(void* host, int, void*, int, int)>(0x4097E0);
// 程序树等空闲时重建。
const auto MarkTreeChanged = reinterpret_cast<void(__thiscall*)(void* host)>(0x469AD0);
// 关掉显示某个对象的页，type 为 1 是程序集。
const auto CloseEditors = reinterpret_cast<void(__thiscall*)(void* host, int type, void* object)>(0x409950);
// 改写当前事务开头的视图状态，撤销时 IDE 会用它重新打开这一页。
const auto SetUndoView = reinterpret_cast<void(__thiscall*)(void* undo, entries::Buffer* view)>(0x50BE10);
const auto RecordRemoval =
    reinterpret_cast<void(__thiscall*)(void* host, void* project, void* assembly, int index, std::uint32_t id)>(0x50EFB0);
// 从程序集表里删除一项，连同它的子程序。
const auto RemoveAssembly = reinterpret_cast<void(__thiscall*)(void* table, std::uint32_t id, int keep_name)>(0x4E9220);

struct Signature {
    std::uintptr_t address;
    std::string_view bytes;  // ?? 的位置写成 \x00，由 mask 说明
    std::string_view mask;
};

// 防止入口被别的插件改过。文件本身的 SHA-256 已经在 Enable 里核对过。
const Signature kSignatures[] = {
    {0x4AA570, {"\x83\xEC\x20\x53\x55\x8B\x6C\x24\x30\x56\x57\x8B\x7C\x24\x34", 15}, "xxxxxxxxxxxxxxx"},
    {0x4097E0, {"\x83\xEC\x08\x8B\x81\x58\x04\x00\x00\x53\x48\x57\x8B\x7C\x24\x14", 16}, "xxxxxxxxxxxxxxxx"},
    {0x469AD0, {"\x8B\x89\x4C\x09\x00\x00\xE9", 7}, "xxxxxxx"},
    {0x409950, {"\x6A\xFF\x68\x00\x00\x00\x00\x64\xA1\x00\x00\x00\x00\x50\x64\x89\x25\x00\x00\x00\x00\x83\xEC\x18", 24},
     "xxx????xxxxxxxxxxxxxxxxx"},
    {0x50BE10, {"\x8B\x41\x30\x83\xC1\x20\x85\xC0\x75\x04\x33\xC0\xEB\x03\x8B\x41\x08", 17}, "xxxxxxxxxxxxxxxxx"},
    {0x50EFB0, {"\x55\x8B\xEC\x6A\xFF\x68\x00\x00\x00\x00\x64\xA1\x00\x00\x00\x00\x50", 17}, "xxxxxx????xxxxxxx"},
    {0x4E9220, {"\x56\x57\x8B\x7C\x24\x0C\x8D\x44\x24\x0C\x6A\x00\x50\x8B\xF1\x57\xE8", 17}, "xxxxxxxxxxxxxxxxx"},
};

void CheckSignatures() {
    for (const Signature& signature : kSignatures) {
        const auto* code = reinterpret_cast<const char*>(signature.address);
        for (std::size_t i = 0; i < signature.bytes.size(); ++i) {
            if (signature.mask[i] == 'x' && code[i] != signature.bytes[i]) {
                char message[120];
                std::snprintf(message, sizeof(message), "内部入口 0x%08X 和预期不同，可能被其他插件改过，不能新建或删除页面",
                              static_cast<unsigned>(signature.address));
                throw Error(Reason::kDisabled, message);
            }
        }
    }
}

// ---------------------------------------------------------------- 工具

class Package {
public:
    Package() { entries::InitPackage(&package_); }
    ~Package() { entries::FreePackage(&package_); }
    Package(const Package&) = delete;
    Package& operator=(const Package&) = delete;
    entries::Package* get() { return &package_; }
    void* part(std::size_t offset) { return &Field<std::byte>(&package_, offset); }

private:
    entries::Package package_;
};

constexpr std::uint32_t kClassKind = 0x40000000;  // 类的编号比普通程序集多这一位
constexpr std::uint32_t kNoBaseClass = 0xFFFFFFFF;  // 基类是“<对象>”

// 解析新页的文本，确认里面只有这一个程序集。返回空表示成功。
std::string Parse(const NewPage& page, Package& package) {
    const std::string source = ToGbk(L".版本 2\r\n") + page.source;
    entries::Buffer buffer;
    entries::InitBuffer(&buffer);
    const bool parsed = entries::AppendBuffer(&buffer, source.c_str(), static_cast<int>(source.size()) + 1) &&
                        entries::ParseText(package.get(), &buffer);
    entries::FreeBuffer(&buffer);
    if (!parsed) {
        return "IDE 不能解析文本，可能是内存不足";
    }
    const Table assemblies(package.part(kAssemblies));
    if (assemblies.count != 1 || Text(assemblies.object(0), 0) != page.name) {
        return "IDE 不接受这个名称。名称要以汉字、字母或下划线开头，不能有空格和标点";
    }
    void* const assembly = assemblies.object(0);
    const auto count = [&](std::size_t table) { return static_cast<int>(Table(package.part(table)).count); };
    if (RecordCount(&Field<std::byte>(assembly, 0x0C)) != page.var_count ||
        static_cast<int>(Field<std::uint32_t>(assembly, 0x3C) / 4) != page.sub_count || count(kSubs) != page.sub_count ||
        Field<int>(package.get(), kLooseBlocks + 8) != 0 || Field<int>(package.get(), kLibraries + 8) != 0 ||
        RecordCount(package.part(kGlobalVars)) != 0 || RecordCount(package.part(kConstants)) != 0 ||
        count(kDataTypes) != 0 || count(kDllCommands) != 0 || count(kForms) != 0) {
        return "IDE 解析出的程序集变量或子程序个数不对。请检查声明行的写法";
    }
    if (page.is_class) {
        const_cast<std::uint32_t&>(assemblies.ids[0]) |= kClassKind;
        Field<std::uint32_t>(assembly, 0x44) = kNoBaseClass;
    }
    return {};
}

bool SameName(std::string_view a, std::string_view b) {
    return code_text::AsciiLower(a) == code_text::AsciiLower(b);
}

int UndoPosition() {
    return At<int>(kUndoPosition);
}

// 撤销到 position，并去掉留下的“重做”。
void Revert(int position) {
    for (int steps = 0; UndoPosition() > position && steps < 100; ++steps) {
        const int before = UndoPosition();
        entries::StepUndo(kHost, 1, 1);
        if (UndoPosition() >= before) {
            break;
        }
    }
    Field<entries::Buffer>(entries::kUndo, 0x0C).length = static_cast<std::uint32_t>(UndoPosition());
}

int IndexOf(const Table& table, std::uint32_t id) {
    for (std::uint32_t i = 0; i < table.count; ++i) {
        if (table.ids[i] == id) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

}  // namespace

AddResult AddPage(const NewPage& page) {
    CheckWritable();
    CheckSignatures();
    AddResult result{false, {PageType::kCode, 0}, {}};
    std::string problem;
    Reason reason = Reason::kUnsupported;
    bool touched = false;
    const DWORD code = guard::Run([&] {
        const Table before(Part(kAssemblies));
        const auto old_count = before.count;
        for (std::uint32_t i = 0; i < before.count; ++i) {
            if (SameName(Text(before.object(i), 0), page.name)) {  // 包括模块里的类
                problem = "已经有同名的程序集或类，请换一个名称";
                return;
            }
        }
        const Table forms(Part(kForms));
        for (std::uint32_t i = 0; i < forms.count; ++i) {
            if (SameName(Text(forms.object(i), 0x0C), page.name)) {
                problem = "已经有同名的窗口，请换一个名称";
                return;
            }
        }
        Package package;
        problem = Parse(page, package);
        if (!problem.empty()) {
            return;
        }
        RestoreBlankLines(*package.get(), page.source);

        touched = true;
        const int undo_position = UndoPosition();
        entries::BeginUndo(entries::kUndo, nullptr);
        MarkTreeChanged(kHost);
        MergePackage(kHost, kProject, package.get(), nullptr, 0, 1);
        RefreshEditors(kHost, 0, nullptr, 0, 0);
        entries::CommitUndo(entries::kUndo, nullptr);

        const Table after(Part(kAssemblies));
        if (after.count == old_count + 1) {
            result.id.object = after.ids[old_count];
            const bool is_class = result.id.object & kClassKind;
            result.matched = FormatPage(result.id, result.text) && is_class == page.is_class &&
                             code_text::SameCode(result.text, page.source);
        }
        if (!result.matched) {
            Revert(undo_position);
            if (Table(Part(kAssemblies)).count != old_count) {
                reason = Reason::kFailed;
                problem = "新建的结果不对，而且没能撤销。请让用户检查程序树，必要时用备份恢复";
            }
        }
    });
    if (code != 0) {
        Fail("新建页面", code, touched);
    }
    if (!problem.empty()) {
        throw Error(reason, problem);
    }
    return result;
}

void DeletePage(PageId id, const std::string& expected) {
    CheckWritable();
    CheckSignatures();
    std::string problem;
    Reason reason = Reason::kUnsupported;
    bool touched = false;
    const DWORD code = guard::Run([&] {
        const Table table(Part(kAssemblies));
        const int index = id.type == PageType::kCode ? IndexOf(table, id.object) : -1;
        if (index < 0) {
            reason = id.type == PageType::kCode ? Reason::kNotFound : Reason::kUnsupported;
            problem = id.type == PageType::kCode ? "找不到这一页，它可能已经被删除，请重新列出页"
                                                 : "只能删除普通程序集和类，不能删除窗口、固定表和资源";
            return;
        }
        void* const assembly = table.object(static_cast<std::uint32_t>(index));
        if (Field<std::uint32_t>(assembly, 0x40) != 0) {
            problem = "这是窗口程序集，不能单独删除。要删除请让用户在 IDE 里删除整个窗口";
            return;
        }
        constexpr std::uint32_t kHidden = 2;
        if (Field<std::uint32_t>(assembly, 0x08) & kHidden) {
            problem = "这是模块里的内容，不能删除";
            return;
        }
        std::string text;
        FormatPage(id, text);
        if (text != expected) {
            reason = Reason::kChanged;
            problem = "这一页的内容已经变了，没有删除。请重新读取并确认后再删除";
            return;
        }

        touched = true;
        const int undo_position = UndoPosition();
        const auto old_count = table.count;
        entries::BeginUndo(entries::kUndo, nullptr);
        void** const editors = At<void**>(0x675B34);
        for (int i = 0; i < At<int>(0x675B38); ++i) {
            const auto& view = Field<entries::PageView>(editors[i], 0);
            if (view.type == static_cast<std::uint32_t>(PageType::kCode) && view.assembly == assembly) {
                entries::Buffer state;
                entries::InitBuffer(&state);
                const auto get_view = Field<void(__thiscall*)(void*, entries::Buffer*)>(Field<void*>(editors[i], 0), 0xD0);
                get_view(editors[i], &state);
                SetUndoView(entries::kUndo, &state);
                entries::FreeBuffer(&state);
                break;
            }
        }
        CloseEditors(kHost, 1, assembly);
        RecordRemoval(kHost, kProject, assembly, index, id.object);
        RemoveAssembly(Part(kAssemblies), id.object, 1);
        RefreshEditors(kHost, 0, nullptr, 0, 0);
        MarkTreeChanged(kHost);
        entries::CommitUndo(entries::kUndo, nullptr);

        const Table after(Part(kAssemblies));
        if (after.count != old_count - 1 || IndexOf(after, id.object) >= 0) {
            Revert(undo_position);
            std::string restored;
            reason = Reason::kFailed;
            problem = FormatPage(id, restored) && restored == expected
                          ? "IDE 没能删除这一页，已经恢复原状"
                          : "删除的结果不对，而且没能恢复。请让用户检查程序树，必要时用备份恢复";
        }
    });
    if (code != 0) {
        Fail("删除页面", code, touched);
    }
    if (!problem.empty()) {
        throw Error(reason, problem);
    }
}

}  // namespace project
