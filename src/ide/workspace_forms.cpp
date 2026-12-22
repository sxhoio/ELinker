// Workspace 的窗口界面，见 form_writer.h。
#include <algorithm>
#include <cstring>
#include <optional>
#include <set>
#include <utility>

#include "ide/checks.h"
#include "ide/code_text.h"
#include "ide/form_edit.h"
#include "ide/form_format.h"
#include "ide/form_plan.h"
#include "ide/form_values.h"
#include "ide/workspace.h"
#include "text.h"

using project::FormData;
using project::PageType;

namespace {

using Problem = Workspace::Problem;
using Reason = project::Error::Reason;

constexpr int kRetries = 3;
constexpr std::size_t kVersions = 8;     // 记着最近读过的几份窗口
constexpr int kReadBudget = 15;          // 读组件自己的属性时，一次最多占用主线程几毫秒
constexpr LONGLONG kLargestFile = 32 << 20;

// ---------------------------------------------------------------- 哈希和冲突

void Add(std::string& text, std::string_view part) {
    const auto size = static_cast<std::uint32_t>(part.size());
    text.append(reinterpret_cast<const char*>(&size), sizeof(size)).append(part);
}

std::uint64_t QuickHash(std::string_view bytes) {  // FNV-1a
    std::uint64_t hash = 14695981039346656037u;
    for (const char c : bytes) {
        hash = (hash ^ static_cast<unsigned char>(c)) * 1099511628211u;
    }
    return hash;
}

forms::Version VersionOf(const FormData& data) {
    const project::FormContent content = project::ContentOf(data);
    std::string all;
    Add(all, data.name);
    Add(all, content.comment);
    forms::Version version;
    for (std::size_t i = 0; i < content.ids.size(); ++i) {
        const std::string& record = content.records[i];
        Add(all, {reinterpret_cast<const char*>(&content.ids[i]), sizeof(content.ids[i])});
        Add(all, record);
        form_format::Item item;
        form_format::Parse(record, item);
        item.children.clear();  // 别人往容器里加组件，不影响改这个容器自己
        version.items[content.ids[i]] = QuickHash(form_format::Build(item, record));
    }
    for (const project::FormBinding& binding : data.bindings) {
        Add(all, std::to_string(binding.component) + "," + std::to_string(binding.event));
        Add(all, binding.sub);
    }
    version.hash = checks::Sha256(all);
    return version;
}

std::string NameOf(const FormData& data, std::uint32_t id) {
    const auto at = std::ranges::find(data.ids, id);
    form_format::Item item;
    if (at != data.ids.end()) {
        form_format::Parse(data.records[static_cast<std::size_t>(at - data.ids.begin())], item);
    }
    return GbkToUtf8(at == data.ids.begin() ? data.name : item.name);
}

// ---------------------------------------------------------------- 文件

// 图片、声音等属性的内容。IDE 是 32 位程序，系统会把它对 System32 的访问换成 SysWOW64，所以打开时关掉这个转换。
std::string LoadFile(const std::string& name) {
    const std::filesystem::path path = FromUtf8(name);
    if (!path.is_absolute()) {
        project::Refuse({"“", name, "”不是文件的完整路径"});
    }
    void* redirection = nullptr;
    const BOOL disabled = Wow64DisableWow64FsRedirection(&redirection);
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (disabled) {
        Wow64RevertWow64FsRedirection(redirection);
    }
    LARGE_INTEGER size{};
    std::string content;
    DWORD count = 0;
    const bool opened = file != INVALID_HANDLE_VALUE && GetFileSizeEx(file, &size);
    if (opened && size.QuadPart <= kLargestFile) {
        content.resize(static_cast<std::size_t>(size.QuadPart));
        if (!ReadFile(file, content.data(), size.LowPart, &count, nullptr)) {
            count = 0;
        }
    }
    if (file != INVALID_HANDLE_VALUE) {
        CloseHandle(file);
    }
    if (!opened || (size.QuadPart <= kLargestFile && count != size.LowPart)) {
        project::Refuse({"读不到文件“", name, "”，请检查路径"});
    }
    if (size.QuadPart > kLargestFile) {
        project::Refuse({"文件“", name, "”超过 32 MB，不能放进组件的属性"});
    }
    if (content.empty()) {
        project::Refuse({"文件“", name, "”是空的"});
    }
    return content;
}

void Describe(const project::FormPlan& plan, forms::Written& written) {
    for (const auto& [name, added] : plan.components) {
        written.components.push_back({GbkToUtf8(name), added});
    }
    for (const std::string& name : plan.removed) {
        written.removed.push_back(GbkToUtf8(name));
    }
    for (const std::string& name : plan.kept_subs) {
        written.kept_subs.push_back(GbkToUtf8(name));
    }
    written.notes = plan.notes;
    written.form = GbkToUtf8(plan.name);
}

// 计划里的改名和新建的子程序。references 和其中的改名依次对应，dry_run 时为空。
void DescribeSteps(const project::FormPlan& plan, const FormData& before, const std::vector<int>& references,
                   forms::Written& written) {
    std::size_t next = 0;
    const auto count = [&] { return next < references.size() ? references[next++] : 0; };
    std::map<std::uint32_t, std::string> subs;
    for (const project::FormBinding& binding : before.bindings) {
        subs[binding.sub_id] = binding.sub;
    }
    for (const project::FormStep& step : plan.steps) {
        if (const auto* item = std::get_if<project::RenameItem>(&step)) {
            written.renamed.push_back({GbkToUtf8(item->old_name), GbkToUtf8(item->new_name), false, count()});
        } else if (const auto* sub = std::get_if<project::RenameSub>(&step)) {
            written.renamed.push_back({GbkToUtf8(subs[sub->sub]), GbkToUtf8(sub->new_name), true, count()});
            subs[sub->sub] = sub->new_name;
        } else if (const auto* add = std::get_if<project::AddEventSub>(&step)) {
            written.new_subs.push_back(GbkToUtf8(add->name));
        }
    }
}

}  // namespace

// ---------------------------------------------------------------- 内部

Workspace::Target Workspace::FindForm(const std::string& name) {
    const std::vector<Target> pages = FindPages({});
    const auto found = std::ranges::find_if(pages, [&](const Target& page) {
        return page.id.type == PageType::kForm && code_text::AsciiLower(page.name) == code_text::AsciiLower(name);
    });
    if (found == pages.end()) {
        std::string all;
        for (const Target& page : pages) {
            if (page.id.type == PageType::kForm) {
                all += (all.empty() ? "“" : "、“") + page.name + "”";
            }
        }
        throw Problem("没有窗口“" + name + "”。" + (all.empty() ? "这个工程里没有窗口" : "现有的窗口：" + all));
    }
    return *found;
}

void Workspace::Remember(forms::Version version) {
    const std::lock_guard lock(forms_mutex_);
    std::erase_if(form_versions_, [&](const forms::Version& each) { return each.hash == version.hash; });
    form_versions_.push_back(std::move(version));
    if (form_versions_.size() > kVersions) {
        form_versions_.pop_front();
    }
}

void Workspace::CheckFormConflict(const std::string& hash, const forms::Version& latest, const FormData& data,
                                  const std::set<std::uint32_t>* used) {
    const std::string wanted = code_text::AsciiLower(hash);
    if (wanted == latest.hash) {
        return;
    }
    std::string changed;
    bool known = false;
    if (used) {
        const std::lock_guard lock(forms_mutex_);
        const auto version = std::ranges::find(form_versions_, wanted, &forms::Version::hash);
        known = version != form_versions_.end();
        for (const std::uint32_t id : known ? *used : std::set<std::uint32_t>()) {
            const auto old = version->items.find(id);
            const auto now = latest.items.find(id);
            if (old == version->items.end() || now == latest.items.end() || old->second != now->second) {
                changed += (changed.empty() ? "“" : "、“") + NameOf(data, id) + "”";
            }
        }
        if (known && changed.empty()) {
            return;  // 变的是别的组件，不影响这次修改
        }
    }
    Remember(latest);
    const std::string message = !known ? "hash 和窗口当前的内容不一致，没有修改。请用 read_form 重新读取，确认后再决定"
                                       : "读取以后" + changed + "已经变了，没有修改。请用 read_form 重新读取这些组件，确认后再决定";
    throw Conflict(message, {GbkToUtf8(data.name), {}, latest.hash, 0, 0}, true);
}

project::FormServices Workspace::FormServicesOf() {
    return {[this](const project::UnitData& unit, const std::vector<project::PropertyEdit>& edits) {
                return main_thread_.Call([&] { return project::ChangeProperties(unit, edits); });
            },
            [this](const project::UnitData& unit) { return main_thread_.Call([&] { return project::ReadProperties(unit); }); },
            [this](const project::UnitData& unit) { return main_thread_.Call([&] { return project::CountTabs(unit); }); },
            LoadFile, [this](const std::string& name) { return main_thread_.Call([&] { return project::IsValidName(name); }); }};
}

// ---------------------------------------------------------------- 接口

forms::View Workspace::ReadForm(const std::string& form, const std::vector<std::string>& components) {
    const Target target = FindForm(form);
    forms::View view;
    view.data = main_thread_.Call([&] { return project::ReadForm(target.id); });
    view.form = project::ParseForm(view.data);
    std::vector<std::uint32_t> wanted;
    const auto& all = view.form.components;
    for (const std::string& name : components) {
        const std::string folded = code_text::AsciiLower(name);
        auto found = std::ranges::find_if(all, [&](const project::FormItem& item) {
            return code_text::AsciiLower(GbkToUtf8(&item == &all.front() ? view.data.name : item.name)) == folded;
        });
        while (found != all.end() && std::ranges::find(wanted, found->id) == wanted.end()) {
            wanted.push_back(found->id);
            found = found->parent ? std::ranges::find(all, found->parent, &project::FormItem::id) : all.end();
        }
    }
    // 组件多时分几次读，让 IDE 有机会处理别的消息。
    while (components.empty() || !wanted.empty()) {
        project::FormProperties part =
            main_thread_.Call([&] { return project::ReadFormProperties(target.id, wanted, kReadBudget); });
        for (project::ComponentKind& kind : part.kinds) {
            if (std::ranges::find(view.properties.kinds, kind.type, &project::ComponentKind::type) == view.properties.kinds.end()) {
                view.properties.kinds.push_back(std::move(kind));
            }
        }
        std::ranges::move(part.components, std::back_inserter(view.properties.components));
        std::ranges::move(part.unreadable, std::back_inserter(view.properties.unreadable));
        if (part.remaining.empty()) {
            break;
        }
        wanted = std::move(part.remaining);
    }
    forms::Version version = VersionOf(view.data);
    view.hash = version.hash;
    Remember(std::move(version));
    return view;
}

forms::Written Workspace::EditForm(const std::string& form, const std::string& hash, const std::vector<forms::Edit>& edits,
                                   bool dry_run) {
    if (edits.empty()) {
        throw Problem("edits 不能为空");
    }
    const std::lock_guard lock(write_mutex_);
    forms::Written written;
    for (int attempt = 0;; ++attempt) {
        RequireIdle();
        CheckSession();
        const std::vector<Target> pages = FindPages({});
        const Target target = FindForm(form);
        project::FormChange change{target.id.object, main_thread_.Call(project::GetEditState), {}, {}, {}, {}};
        const FormData data = main_thread_.Call([&] { return project::ReadForm(target.id); });
        const project::ComponentClasses classes = main_thread_.Call(project::ListComponentClasses);
        project::PlanInput input{data, classes, main_thread_.Call([&] { return project::ListFormSubs(data.assembly_id); }), {}};
        for (const Target& page : pages) {
            if ((page.id.type == PageType::kForm || page.id.type == PageType::kCode) && !(page.id == target.id)) {
                input.taken_names.insert(names::Fold(checks::Gbk(page.name, "名称")));
            }
        }
        const forms::Version latest = VersionOf(data);
        project::FormPlan plan;
        try {
            plan = project::PlanForm(input, edits, FormServicesOf());
        } catch (const project::PlanProblem& problem) {
            // 窗口在读取以后变过时，做不到往往是因为看到的内容旧了。
            if (code_text::AsciiLower(hash) != latest.hash) {
                Remember(latest);
                throw Conflict("窗口在读取以后变过，按现在的内容做不到：" + std::string(problem.what()) + "。请用 read_form 重新读取",
                               {target.name, {}, latest.hash, 0, 0}, true);
            }
            throw Problem(problem.what());
        }
        CheckFormConflict(hash, latest, data, &plan.used);

        const std::string backup = std::exchange(written.backup, {});
        written = {};
        written.backup = backup;
        Describe(plan, written);
        written.assembly = GbkToUtf8(data.assembly);
        if (dry_run || !plan.changes()) {
            DescribeSteps(plan, data, {}, written);
            written.hash = dry_run ? std::string() : latest.hash;
            return written;
        }
        main_thread_.Call([] { return project::CheckWritable(), true; });  // 不能写入时不用做备份
        if (std::string path = Backup(); !path.empty()) {
            written.backup = std::move(path);
        }
        RequireIdle();
        change.steps = plan.steps;
        change.content = plan.content;
        change.name = plan.name;
        project::FormChanged changed;
        try {
            changed = main_thread_.Call([&] { return project::WriteForm(change); });
        } catch (const project::Error& error) {
            // 读完以后用户又改了工程。没有写入，在新内容上重来。
            if (error.reason != Reason::kChanged) {
                throw;
            }
            if (attempt == kRetries) {
                throw project::Error(Reason::kBusy, "用户正在不停地修改工程，没有修改。请稍后再试");
            }
            continue;
        }
        DescribeSteps(plan, data, changed.references, written);
        for (const std::string& line : changed.unclear) {
            written.notes.push_back("这一行本来就有错，看不出指向谁，名称没有改：" + line);
        }
        written.assembly = GbkToUtf8(changed.data.assembly);
        forms::Version version = VersionOf(changed.data);
        written.hash = version.hash;
        Remember(std::move(version));
        return written;
    }
}

forms::Written Workspace::AddForm(const forms::NewForm& form) {
    const std::string name = checks::Name(form.name);
    if (form.width < 0 || form.width > 32767 || form.height < 0 || form.height > 32767) {
        throw Problem("窗口的宽度和高度要在 1 到 32767 之间");
    }
    const std::lock_guard lock(write_mutex_);
    std::string backup;
    for (int attempt = 0;; ++attempt) {
        RequireIdle();
        CheckSession();
        if (!main_thread_.Call([&] { return project::IsValidName(name); })) {
            throw Problem("名称“" + form.name + "”不合法，易语言不接受");
        }
        project::FormChange change{0, main_thread_.Call(project::GetEditState), {}, {}, {}, name};
        const project::ComponentClasses classes = main_thread_.Call(project::ListComponentClasses);
        const project::FormSize size = main_thread_.Call(project::DefaultFormSize);

        // 先假定新窗口已经按 IDE 的默认样子建好，在它上面做计划。
        form_format::Item window;
        window.type = form_format::kWindowType;
        window.left = 50;
        window.top = 50;
        window.width = size.width;
        window.height = size.height;
        window.cursor.assign(4, '\0');
        window.state = form_format::kVisible;
        FormData data;
        data.name = name;
        data.ids = {project::kNewWindow};
        data.records = {form_format::Build(window, {})};
        project::PlanInput input{data, classes, {}, {}};
        input.is_new = true;
        input.width = form.width;
        input.height = form.height;
        for (const Target& page : FindPages({})) {
            if (page.id.type == PageType::kForm || page.id.type == PageType::kCode) {
                input.taken_names.insert(names::Fold(checks::Gbk(page.name, "名称")));
            }
        }
        if (input.taken_names.contains(names::Fold(name))) {
            throw Problem("已经有窗口或程序集叫“" + form.name + "”，请换一个名称");
        }
        std::optional<FormData> like;
        if (!form.like.empty()) {
            const Target source = FindForm(form.like);
            like = main_thread_.Call([&] { return project::ReadForm(source.id); });
            input.like = &*like;
        }
        project::FormPlan plan;
        try {
            plan = project::PlanForm(input, form.edits, FormServicesOf());
        } catch (const project::PlanProblem& problem) {
            throw Problem(problem.what());
        }

        main_thread_.Call([] { return project::CheckWritable(), true; });
        if (std::string path = Backup(); !path.empty()) {
            backup = std::move(path);
        }
        RequireIdle();
        change.steps = plan.steps;
        change.content = plan.content;
        change.name = plan.name;
        project::FormChanged changed;
        try {
            changed = main_thread_.Call([&] { return project::WriteForm(change); });
        } catch (const project::Error& error) {
            if (error.reason != Reason::kChanged) {
                throw;
            }
            if (attempt == kRetries) {
                throw project::Error(Reason::kBusy, "用户正在不停地修改工程，没有修改。请稍后再试");
            }
            continue;
        }
        forms::Written written;
        Describe(plan, written);
        DescribeSteps(plan, data, changed.references, written);
        written.assembly = GbkToUtf8(changed.data.assembly);
        written.backup = backup;
        forms::Version version = VersionOf(changed.data);
        written.hash = version.hash;
        Remember(std::move(version));
        return written;
    }
}

forms::Written Workspace::DeleteForm(const std::string& form, const std::string& hash) {
    const std::lock_guard lock(write_mutex_);
    forms::Written written;
    for (int attempt = 0;; ++attempt) {
        RequireIdle();
        CheckSession();
        const Target target = FindForm(form);
        const project::EditState state = main_thread_.Call(project::GetEditState);
        const FormData data = main_thread_.Call([&] { return project::ReadForm(target.id); });
        CheckFormConflict(hash, VersionOf(data), data, nullptr);
        main_thread_.Call([] { return project::CheckWritable(), true; });
        if (std::string path = Backup(); !path.empty()) {
            written.backup = std::move(path);
        }
        RequireIdle();
        try {
            main_thread_.Call([&] { return project::RemoveForm(target.id.object, state), true; });
        } catch (const project::Error& error) {
            if (error.reason != Reason::kChanged) {
                throw;
            }
            if (attempt == kRetries) {
                throw project::Error(Reason::kBusy, "用户正在不停地修改工程，没有删除。请稍后再试");
            }
            continue;
        }
        written.form = target.name;
        written.assembly = GbkToUtf8(data.assembly);
        for (const project::FormBinding& binding : data.bindings) {
            written.kept_subs.push_back(GbkToUtf8(binding.sub));
        }
        if (target.name == "_启动窗口") {
            written.notes.push_back("这是程序的启动窗口，删掉以后要有“_启动子程序”或者另一个“_启动窗口”，否则不能编译");
        }
        return written;
    }
}

std::vector<forms::Event> Workspace::ListFormEvents(std::uint32_t type) {
    const project::ComponentClasses classes = main_thread_.Call(project::ListComponentClasses);
    const auto found = std::ranges::find(classes.classes, type, &project::ComponentClass::type);
    std::vector<forms::Event> events;
    const auto add = [&](const std::vector<project::ComponentClass::Event>& all) {
        for (const project::ComponentClass::Event& event : all) {
            if (!event.hidden && !event.name.empty()) {
                events.push_back({GbkToUtf8(event.name), GbkToUtf8(event.parameters), GbkToUtf8(event.result)});
            }
        }
    };
    if (found != classes.classes.end()) {
        add(found->events);
        if (!found->invisible && type != form_format::kMenuType) {
            add(classes.common_events);
        }
    }
    return events;
}

std::string Workspace::HotKeyText(std::uint32_t hot_key) {
    const std::vector<std::string> keys = main_thread_.Call(project::ListComponentClasses).hot_keys;
    return hot_key > 0 && hot_key < keys.size() ? GbkToUtf8(keys[hot_key]) : std::string();
}
