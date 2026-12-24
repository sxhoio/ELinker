// Workspace 读写常量、图片和声音，见 records.h。
#include <algorithm>
#include <iterator>
#include <set>
#include <utility>

#include "ide/checks.h"
#include "ide/code_text.h"
#include "ide/commands.h"
#include "ide/record_format.h"
#include "ide/record_store.h"
#include "ide/records.h"
#include "ide/workspace.h"
#include "text.h"

using project::PageType;
using records::Type;

namespace {

using Problem = Workspace::Problem;

constexpr int kRetries = 3;
constexpr int kPreview = 100;                      // 长文本默认只给开头这么多个字
constexpr LONGLONG kLargestFile = 64 << 20;  // 32 位的 IDE 要在内存里同时放几份。合计的上限见 record_store.cpp

const char* KindName(PageType type) {
    return type == PageType::kPicture ? "图片" : type == PageType::kSound ? "声音" : "常量";
}

record_format::Record Split(PageType type, const std::string& content) {
    record_format::Record record;
    if (!record_format::Split(type, content, record)) {
        throw Problem(std::string("有一个") + KindName(type) + "的内部格式和预期不同，不能读写");
    }
    return record;
}

bool IsText(Type type) {
    return type == Type::kText || type == Type::kLongText || type == Type::kInvalid;
}

std::string Replace(const std::string& text, std::string_view from, std::string_view to) {
    std::string result;
    std::size_t begin = 0;
    for (std::size_t i = text.find(from); i != text.npos; i = text.find(from, begin)) {
        result.append(text, begin, i - begin).append(to);
        begin = i + from.size();
    }
    return result.append(text, begin);
}

std::string Comment(const std::string& comment) {
    if (std::ranges::any_of(comment, [](char c) { return c >= 0 && c < ' '; })) {
        throw Problem("备注不能换行，也不能有制表符这类控制字符");
    }
    return checks::Gbk(comment, "备注");
}

void SetPublic(bool is_public, record_format::Record& record) {
    record.flags = static_cast<std::uint16_t>(is_public ? record.flags | record_format::kPublic
                                                        : record.flags & ~record_format::kPublic);
}

// 只留开头的 kPreview 个字，返回全文的字数；不长时原样不动，返回空。
std::optional<int> Shorten(std::string& text) {
    int count = 0;
    std::size_t cut = 0;
    for (std::size_t i = 0; i < text.size(); ++i) {
        if ((text[i] & 0xC0) != 0x80 && count++ == kPreview) {
            cut = i;
        }
    }
    if (count <= kPreview) {
        return std::nullopt;
    }
    text.resize(cut);
    return count;
}

records::Constant ToConstant(const record_format::Record& record, const std::string& content, bool full) {
    const Type type = record_format::TypeOf(record);
    std::string value = record_format::ValueOf(record);
    if (IsText(type)) {
        value = Replace(GbkToUtf8(value), "\r\n", "\n");
    }
    const std::optional<int> length = full || !IsText(type) ? std::nullopt : Shorten(value);
    return {GbkToUtf8(record.name), type, std::move(value), length, (record.flags & record_format::kPublic) != 0,
            GbkToUtf8(record.comment), checks::Sha256(content)};
}

records::Resource ToResource(PageType type, const record_format::Record& record, const std::string& content) {
    const std::string_view file = record_format::FileOf(record);
    return {type, GbkToUtf8(record.name), static_cast<std::uint32_t>(file.size()), record_format::FormatOf(file),
            (record.flags & record_format::kPublic) != 0, GbkToUtf8(record.comment), checks::Sha256(content)};
}

// hash 对不上时，和代码一样把最新的内容带给调用者。batch 表示同一批里还有别的项。
[[noreturn]] void ThrowConflict(const std::string& name, std::string text, const std::string& hash, bool has_hash,
                                bool batch = false) {
    const std::string unchanged = batch ? "这一批的所有项都没有修改" : "没有修改";
    throw Workspace::Conflict(
        has_hash ? "“" + name + "”的内容已经变了，" + unchanged + "。下面是最新的内容和 item_hash，请确认后再决定"
                 : "已经有“" + name + "”，修改或删除它要带上 item_hash。" + unchanged + "，下面是现在的内容和 item_hash",
        {name, std::move(text), hash, 1, 1}, true);
}

std::string Describe(const records::Constant& constant) {
    std::string text = ".常量 " + constant.name + ", \"" +
                       (IsText(constant.type) ? "“" + constant.value + "”" : constant.value) + "\"" +
                       (constant.is_public ? ", 公开" : ", ") + ", " + constant.comment;
    if (constant.full_length) {
        text += "\n（文本共 " + std::to_string(*constant.full_length) + " 个字，这里只有开头）";
    }
    return text;
}

std::string Describe(const records::Resource& resource) {
    return std::string(".") + KindName(resource.type) + " " + resource.name + (resource.is_public ? ", 公开" : ", ") + ", " +
           resource.comment + "\n（" + std::to_string(resource.size) + " 字节，格式 " + resource.format + "）";
}

// 按名称找记录，不区分英文大小写，不包括模块里隐藏的。
std::vector<std::uint32_t> Find(const std::vector<project::RecordName>& names, PageType type, const std::string& name) {
    const std::string wanted = code_text::AsciiLower(name);
    std::vector<std::uint32_t> found;
    for (const project::RecordName& record : names) {
        if (record.type == type && !record.hidden && !record.name.empty() &&
            code_text::AsciiLower(GbkToUtf8(record.name)) == wanted) {
            found.push_back(record.id);
        }
    }
    return found;
}

// 代码里都用“#名称”引用，所以三种内容、模块和支持库里的常量都不能重名。names 是修改以后的全部名称，只检查 touched 里的。
void CheckDuplicates(MainThread& main_thread, const std::vector<project::RecordName>& names,
                     const std::set<std::string>& touched) {
    std::set<std::string> seen;
    for (const project::RecordName& record : names) {
        const std::string name = code_text::AsciiLower(GbkToUtf8(record.name));
        if (touched.contains(name) && !seen.insert(name).second) {
            throw Problem("名称“" + GbkToUtf8(record.name) + "”重复，没有修改。常量、图片、声音和模块里的公开常量都不能重名");
        }
    }
    // 和支持库的常量重名时，IDE 编译到引用它的地方会弹框要用户选，例如“#日”。
    for (const std::string& name : touched) {
        for (const commands::Command& found : commands::Search(main_thread, {name}).found) {
            if (found.kind == commands::Command::Kind::kConstant && code_text::AsciiLower(found.name) == "#" + name) {
                throw Problem("名称“" + name + "”和支持库“" + found.library + "”的常量 " + found.name +
                              " 重复，编译时无法区分，没有修改。请换一个名称");
            }
        }
    }
}

// 图片组由 IDE 的专用窗口编辑，这里只能列出和导出。
void RequireNotImageList(const records::Resource& resource) {
    if (resource.format == "image_list") {
        throw Problem("“" + resource.name + "”是图片组，不能替换或删除，没有修改。请让用户在 IDE 里处理");
    }
}

// IDE 是 32 位程序，系统会把它对 System32 的访问悄悄换成 SysWOW64 里的另一份文件，所以打开时关掉这个转换。
HANDLE OpenFile(const std::filesystem::path& path, DWORD access, DWORD share, DWORD creation) {
    void* redirection = nullptr;
    const BOOL disabled = Wow64DisableWow64FsRedirection(&redirection);
    const HANDLE file = CreateFileW(path.c_str(), access, share, nullptr, creation, FILE_ATTRIBUTE_NORMAL, nullptr);
    const DWORD error = GetLastError();
    if (disabled) {
        Wow64RevertWow64FsRedirection(redirection);
    }
    SetLastError(error);
    return file;
}

std::string LoadFile(const std::filesystem::path& path) {
    const std::string shown = ToUtf8(path.wstring());
    if (!path.is_absolute()) {
        throw Problem("file_path 要写完整路径");
    }
    const HANDLE file = OpenFile(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, OPEN_EXISTING);
    LARGE_INTEGER size{};
    if (file == INVALID_HANDLE_VALUE || !GetFileSizeEx(file, &size)) {
        CloseHandle(file);
        throw Problem("读不到文件“" + shown + "”，请检查路径，它要是一个能读取的文件");
    }
    std::string content;
    bool complete = false;
    if (size.QuadPart <= kLargestFile) {
        content.resize(static_cast<std::size_t>(size.QuadPart));
        DWORD count = 0;
        char extra;
        complete = ReadFile(file, content.data(), size.LowPart, &count, nullptr) && count == size.LowPart &&
                   ReadFile(file, &extra, 1, &count, nullptr) && count == 0;
    }
    CloseHandle(file);
    if (size.QuadPart > kLargestFile) {
        throw Problem("文件超过 64 MB，IDE 的内存放不下，没有加入");
    }
    if (!complete) {
        throw Problem("文件“" + shown + "”没有读完整，它可能正被别的程序修改");
    }
    return content;
}

}  // namespace

// 由 plan() 读取最新的内容、核对并得出改动，再写入。读完以后又变了就重来，所以 plan 可能调用几次。
// 返回这次新做的工程备份的路径。
template <class Plan>
std::string Workspace::ChangeRecords(PageType type, const std::string& beyond_text, Plan plan) {
    Writing writing(*this, beyond_text);
    std::string backup;
    for (int attempt = 0;; ++attempt) {
        RequireIdle();
        CheckSession();
        const std::vector<project::RecordChange> changes = plan();
        if (std::ranges::all_of(changes, [](const auto& change) { return change.id && change.content == change.expected; })) {
            return backup;
        }
        main_thread_.Call([] { return project::CheckWritable(), true; });  // 不能写入时不用做备份
        if (std::string path = writing.Backup(); !path.empty()) {
            backup = std::move(path);
        }
        RequireIdle();
        try {
            writing.Call([&] { return project::ChangeRecords(type, changes), true; });
            // 名称没有改也没有删，代码里的文字就不会变。
            if (std::ranges::all_of(changes, [&](const project::RecordChange& change) {
                    record_format::Record old, now;
                    return !change.id || (record_format::Split(type, change.expected, old) &&
                                          record_format::Split(type, change.content, now) && old.name == now.name);
                })) {
                writing.Only(type == PageType::kConstant
                                 ? std::vector<Writing::Touched>{{{type, 0}, project::FixedPageName(type)}}
                                 : std::vector<Writing::Touched>());
            }
            return backup;
        } catch (const project::Error& error) {
            if (error.reason != project::Error::Reason::kChanged) {
                throw;
            }
            if (attempt == kRetries) {
                throw project::Error(project::Error::Reason::kBusy, "用户正在不停地修改这些内容，没有修改。请稍后再试");
            }
        }
    }
}

// ---------------------------------------------------------------- 常量

std::vector<records::Constant> Workspace::ReadConstants(const std::string& filter, bool full) {
    std::vector<records::Constant> found;
    for (const project::Record& raw : main_thread_.Call(project::ReadConstants)) {
        const record_format::Record record = Split(PageType::kConstant, raw.content);
        if (record.name.empty() || record.flags & record_format::kHidden ||
            (!filter.empty() && !code_text::MatchWildcard(filter, GbkToUtf8(record.name)))) {
            continue;
        }
        found.push_back(ToConstant(record, raw.content, full));
    }
    return found;
}

records::ConstantsWritten Workspace::WriteConstants(const std::vector<records::ConstantEdit>& edits) {
    if (edits.empty()) {
        throw Problem("items 不能为空");
    }
    records::ConstantsWritten written;
    written.backup = ChangeRecords(PageType::kConstant, {}, [&] {
        const std::vector<project::Record> constants = main_thread_.Call(project::ReadConstants);
        std::vector<project::RecordName> names = main_thread_.Call(project::ListRecords);
        const std::vector<project::RecordName> old_names = names;
        std::vector<project::RecordChange> changes;
        std::set<std::string> touched;
        written.items.clear();
        for (std::size_t i = 0; i < edits.size(); ++i) {
            const records::ConstantEdit& edit = edits[i];
            const auto fail = [&](const std::string& reason) {
                throw Problem("第 " + std::to_string(i + 1) + " 项“" + edit.name + "”：" + reason + "。所有项都没有修改");
            };
            // 找到要改的那一个。有重名时取 hash 相符的。
            const project::Record* old = nullptr;
            for (const std::uint32_t id : Find(old_names, PageType::kConstant, edit.name)) {
                const auto found = std::ranges::find(constants, id, &project::Record::id);
                if (found != constants.end() &&
                    (!old || checks::Sha256(found->content) == code_text::AsciiLower(edit.hash))) {
                    old = &*found;
                }
            }
            record_format::Record record;
            if (old) {
                record = Split(PageType::kConstant, old->content);
                if (const std::string hash = checks::Sha256(old->content); hash != code_text::AsciiLower(edit.hash)) {
                    ThrowConflict(edit.name, Describe(ToConstant(record, old->content, false)), hash, !edit.hash.empty(),
                                  edits.size() > 1);
                }
                if (std::ranges::find(changes, old->id, &project::RecordChange::id) != changes.end()) {
                    fail("同一个常量出现了两次，请合并成一项");
                }
            } else if (edit.remove || !edit.hash.empty()) {
                fail("没有这个常量，它可能已经被删除或改名");
            }
            if (edit.remove) {
                changes.push_back({old->id, old->content, {}});
                std::erase_if(names, [&](const auto& name) { return name.id == old->id; });
                written.items.push_back({edit.name, std::nullopt, {}, false});
                continue;
            }

            if (!old || edit.new_name) {
                const std::string name = edit.new_name.value_or(edit.name);
                record.name = checks::Name(name);
                touched.insert(code_text::AsciiLower(name));
                if (old) {
                    std::ranges::find(names, old->id, &project::RecordName::id)->name = record.name;
                } else {
                    names.push_back({0, PageType::kConstant, record.name, false});
                }
            }
            if (edit.comment) {
                record.comment = Comment(*edit.comment);
            }
            SetPublic(edit.is_public.value_or(record.flags & record_format::kPublic), record);
            if (!old && !edit.type && edit.value) {
                fail("新增常量要指定 type");
            }
            if (!old || edit.type || edit.value) {
                const Type old_type = old ? record_format::TypeOf(record) : Type::kEmpty;
                const Type type = edit.type.value_or(old_type);
                std::string value = old ? record_format::ValueOf(record) : std::string();
                if (type == Type::kEmpty) {
                    value = edit.value.value_or(std::string());
                } else if (edit.value && IsText(type)) {
                    // 易语言的换行是 \r\n。原来只用 \n 的保持不变。
                    const bool only_line_feed =
                        IsText(old_type) && value.find('\n') != value.npos && value.find("\r\n") == value.npos;
                    value = Replace(checks::Gbk(*edit.value, "值"), "\r\n", "\n");
                    value = only_line_feed ? value : Replace(value, "\n", "\r\n");
                } else if (edit.value) {
                    value = *edit.value;
                } else if (IsText(old_type) && !IsText(type)) {
                    value = GbkToUtf8(value);
                }
                if (const std::string problem = record_format::SetValue(type, value, record); !problem.empty()) {
                    fail(problem);
                }
            }
            std::string content = record_format::Join(record);
            written.items.push_back(
                {GbkToUtf8(record.name), record_format::TypeOf(record), checks::Sha256(content), old == nullptr});
            changes.push_back({old ? old->id : 0, old ? old->content : std::string(), std::move(content)});
        }
        CheckDuplicates(main_thread_, names, touched);
        return changes;
    });
    return written;
}

// ---------------------------------------------------------------- 图片和声音

std::vector<records::Resource> Workspace::ListResources(std::optional<PageType> type) {
    std::vector<records::Resource> found;
    for (const project::RecordName& item : main_thread_.Call(project::ListRecords)) {
        if (item.type == PageType::kConstant || (type && item.type != *type) || item.hidden || item.name.empty()) {
            continue;
        }
        const std::string content = main_thread_.Call([&] { return project::ReadRecord(item.id); });
        found.push_back(ToResource(item.type, Split(item.type, content), content));
    }
    return found;
}

records::ResourceWritten Workspace::AddResource(const records::ResourceFile& file) {
    const std::string data = LoadFile(file.file);
    records::ResourceWritten written{};
    written.backup = ChangeRecords(file.type, std::string("加入") + KindName(file.type) + "“" + file.name + "”", [&] {
        std::vector<project::RecordName> names = main_thread_.Call(project::ListRecords);
        const std::vector<std::uint32_t> ids = Find(names, file.type, file.name);
        record_format::Record record;
        std::string old;
        if (ids.empty()) {
            if (!file.hash.empty()) {
                throw Problem(std::string("没有名为“") + file.name + "”的" + KindName(file.type) + "，它可能已经被删除或改名，没有修改");
            }
            record.name = checks::Name(file.name);
            names.push_back({0, file.type, record.name, false});
            CheckDuplicates(main_thread_, names, {code_text::AsciiLower(file.name)});
        } else {
            old = main_thread_.Call([&] { return project::ReadRecord(ids.front()); });
            record = Split(file.type, old);
            const records::Resource latest = ToResource(file.type, record, old);
            RequireNotImageList(latest);
            if (latest.hash != code_text::AsciiLower(file.hash)) {
                ThrowConflict(file.name, Describe(latest), latest.hash, !file.hash.empty());
            }
        }
        if (file.comment) {
            record.comment = Comment(*file.comment);
        }
        SetPublic(file.is_public.value_or(record.flags & record_format::kPublic), record);
        record_format::SetFile(data, record);
        std::string content = record_format::Join(record);
        written.resource = ToResource(file.type, record, content);
        written.replaced = !ids.empty();
        std::vector<project::RecordChange> changes;
        changes.push_back({ids.empty() ? 0 : ids.front(), std::move(old), std::move(content)});
        return changes;
    });
    return written;
}

records::Resource Workspace::ExportResource(PageType type, const std::string& name, const std::filesystem::path& path) {
    const std::string shown = ToUtf8(path.wstring());
    if (!path.is_absolute()) {
        throw Problem("file_path 要写完整路径");
    }
    const std::vector<std::uint32_t> ids = Find(main_thread_.Call(project::ListRecords), type, name);
    if (ids.size() != 1) {
        throw Problem(ids.empty() ? std::string("没有名为“") + name + "”的" + KindName(type)
                                  : std::string("有几个") + KindName(type) + "都叫“" + name + "”，请让用户先改名");
    }
    const std::string content = main_thread_.Call([&] { return project::ReadRecord(ids.front()); });
    const record_format::Record record = Split(type, content);
    const std::string_view data = record_format::FileOf(record);
    const HANDLE file = OpenFile(path, GENERIC_WRITE | DELETE, 0, CREATE_NEW);
    if (file == INVALID_HANDLE_VALUE) {
        throw Problem(GetLastError() == ERROR_FILE_EXISTS ? "文件“" + shown + "”已经存在，没有覆盖。请换一个文件名"
                                                          : "不能创建文件“" + shown + "”，请检查目录是否存在、能不能写入");
    }
    DWORD size = 0;
    const bool ok = WriteFile(file, data.data(), static_cast<DWORD>(data.size()), &size, nullptr) && size == data.size();
    if (!ok) {
        FILE_DISPOSITION_INFO remove{TRUE};
        SetFileInformationByHandle(file, FileDispositionInfo, &remove, sizeof(remove));
    }
    CloseHandle(file);
    if (!ok) {
        throw Problem("文件“" + shown + "”没有写成功，可能是磁盘空间不够");
    }
    return ToResource(type, record, content);
}

std::string Workspace::DeleteResource(PageType type, const std::string& name, const std::string& hash) {
    return ChangeRecords(type, std::string("删除") + KindName(type) + "“" + name + "”", [&] {
        const std::vector<std::uint32_t> ids = Find(main_thread_.Call(project::ListRecords), type, name);
        if (ids.empty()) {
            throw Problem(std::string("没有名为“") + name + "”的" + KindName(type) + "，没有删除");
        }
        std::string content = main_thread_.Call([&] { return project::ReadRecord(ids.front()); });
        const records::Resource latest = ToResource(type, Split(type, content), content);
        RequireNotImageList(latest);
        if (latest.hash != code_text::AsciiLower(hash)) {
            ThrowConflict(name, Describe(latest), latest.hash, !hash.empty());
        }
        std::vector<project::RecordChange> changes;
        changes.push_back({ids.front(), std::move(content), {}});
        return changes;
    });
}
