// Workspace 的改名，见 workspace.h 和 rename.h。
#include <algorithm>
#include <utility>

#include "ide/checks.h"
#include "ide/code_text.h"
#include "ide/commands.h"
#include "ide/page_writer.h"
#include "ide/workspace.h"

// 在 workspace.cpp 里。
std::string MismatchProblem(std::string_view wanted, std::string_view actual);

using project::NameChange;
using project::NameKind;
using project::PageType;

namespace {

using Problem = Workspace::Problem;

constexpr int kRetries = 3;
constexpr int kMentions = 20;  // 文本和注释里还有旧名称的地方，最多列出这么多

std::string ToText(std::string_view raw) {
    std::string text = GbkToUtf8(raw);
    std::erase(text, '\r');
    return text;
}

// 把 from 这一行里的“<文本长度: N>”照抄到 line 上。
void CopyTextLength(std::string_view from, std::string& line) {
    constexpr std::string_view kMark = "\"<文本长度: ";
    const std::size_t source = from.find(kMark);
    const std::size_t target = line.find(kMark);
    if (source != from.npos && target != std::string::npos) {
        line.replace(target, line.find('>', target) - target, from.substr(source, from.find('>', source) - source));
    }
}

std::string JoinLines(const std::vector<std::string_view>& lines, int first, int last) {
    std::string text;
    for (int i = first; i <= last; ++i) {
        text.append(lines[static_cast<std::size_t>(i) - 1]).append("\n");
    }
    return text;
}

// 把 page 的第 first 到 last 行换成 text。
std::string Splice(std::string_view page, int first, int last, const std::string& text) {
    const auto lines = code_text::Lines(page);
    return JoinLines(lines, 1, first - 1) + text + JoinLines(lines, last + 1, static_cast<int>(lines.size()));
}

// 把声明行里的名称 from 换成 to，before 是它前面的部分。
std::string ReplaceName(std::string text, const std::string& before, const std::string& from, const std::string& to) {
    for (std::size_t at = 0; (at = text.find(before + from, at)) != std::string::npos; ++at) {
        const std::size_t end = at + before.size() + from.size();
        if (end == text.size() || text[end] == ',' || text[end] == '\n') {
            return text.replace(at + before.size(), from.size(), to);
        }
    }
    return text;
}

// 声明行里的名称：关键字后面、第一个逗号前面。
std::string_view NameIn(std::string_view line) {
    const auto begin = line.find_first_not_of(' ', line.find(' ', line.find_first_not_of(' ')));
    if (begin == std::string_view::npos) {
        return {};
    }
    line = line.substr(begin, line.find(',', begin) - begin);
    return line.substr(0, line.find_last_not_of(' ') + 1);
}

bool StartsWith(std::string_view line, std::string_view keyword) {
    line.remove_prefix(std::min(line.find_first_not_of(' '), line.size()));
    return line.starts_with(keyword) && line.substr(keyword.size()).starts_with(' ');
}

struct Declaration {
    NameKind kind;
    int index;  // 同类声明里的第几个，从 0 数起
    code_text::Item item;
};

// 页文本里的全部声明，不包括图片和声音。
std::vector<Declaration> Declarations(std::string_view text) {
    constexpr std::pair<std::string_view, NameKind> kKinds[] = {
        {".子程序", NameKind::kSub},        {".程序集", NameKind::kAssembly},   {".程序集变量", NameKind::kAssemblyVar},
        {".数据类型", NameKind::kDataType}, {".DLL命令", NameKind::kDllCommand}, {".全局变量", NameKind::kGlobalVar},
        {".常量", NameKind::kConstant}};
    std::vector<Declaration> found;
    std::map<NameKind, int> counts;
    for (const code_text::Item& item : code_text::Items(text)) {
        const auto kind = std::ranges::find_if(kKinds, [&](const auto& each) { return StartsWith(item.line, each.first); });
        if (kind != std::end(kKinds)) {
            found.push_back({kind->second, counts[kind->second]++, item});
        }
    }
    return found;
}

struct Member {
    NameKind kind;
    int index;
    std::string name;
};

// 一个声明里的参数、局部变量或成员。text 从声明的第一行开始。
std::vector<Member> Members(NameKind kind, std::string_view text) {
    std::vector<Member> found;
    std::map<NameKind, int> counts;
    for (const std::string_view line : code_text::Lines(text)) {
        NameKind member;
        if (kind == NameKind::kSub && line.starts_with(".参数 ")) {
            member = NameKind::kParameter;
        } else if (kind == NameKind::kSub && line.starts_with(".局部变量 ")) {
            member = NameKind::kLocal;
        } else if (kind == NameKind::kDataType && StartsWith(line, ".成员")) {
            member = NameKind::kMember;
        } else if (kind == NameKind::kDllCommand && StartsWith(line, ".参数")) {
            member = NameKind::kDllParameter;
        } else {
            continue;
        }
        found.push_back({member, counts[member]++, std::string(NameIn(line))});
    }
    return found;
}

std::vector<std::string> NamesOf(const std::vector<Member>& members, NameKind kind) {
    std::vector<std::string> found;
    for (const Member& member : members) {
        if (member.kind == kind) {
            std::string bad;
            found.push_back(Utf8ToGbk(member.name, bad).value_or(std::string()));
        }
    }
    return found;
}

// 和支持库、模块里的命令、数据类型或常量重名时，代码里写这个名称就分不清是哪一个。
void CheckLibraries(MainThread& main_thread, const NameChange& change, bool is_class) {
    using Kind = commands::Command::Kind;
    const bool is_call = change.kind == NameKind::kSub || change.kind == NameKind::kDllCommand;
    const bool is_type = change.kind == NameKind::kDataType || (change.kind == NameKind::kAssembly && is_class);
    const bool is_constant = change.kind == NameKind::kConstant;
    if (!is_call && !is_type && !is_constant) {
        return;
    }
    const std::string name = GbkToUtf8(change.new_name);
    constexpr const char* kBasicTypes[] = {"通用型", "字节型",       "短整数型",   "整数型",     "长整数型", "小数型",
                                           "逻辑型", "双精度小数型", "日期时间型", "子程序指针", "字节集",   "文本型"};
    if (is_type && std::ranges::find(kBasicTypes, name) != std::end(kBasicTypes)) {
        throw Problem("“" + name + "”是基本数据类型，没有修改。请换一个名称");
    }
    const std::string wanted = code_text::AsciiLower((is_constant ? "#" : "") + name);
    for (const commands::Command& found : commands::Search(main_thread, {name}).found) {
        const bool same_kind = is_call   ? found.kind == Kind::kCommand || found.kind == Kind::kModuleSub
                               : is_type ? found.kind == Kind::kDataType
                                         : found.kind == Kind::kConstant;
        if (same_kind && code_text::AsciiLower(found.name) == wanted) {
            throw Problem("名称“" + name + "”和“" + found.library + "”里的" +
                          (is_call ? "命令" : is_type ? "数据类型" : "常量") + "重名，没有修改。请换一个名称");
        }
    }
}

const char* KindText(NameKind kind) {
    switch (kind) {
        case NameKind::kSub: return "参数或局部变量";
        case NameKind::kDataType: return "成员";
        case NameKind::kDllCommand: return "参数";
        default: return "";
    }
}

}  // namespace

struct Workspace::PreparedRename {
    project::RenameRequest request;
    std::vector<std::string> names;  // 和 request.pages 一一对应的页名
    std::string backup;
};

// 读取所有相关的页，并做好写入前的检查和备份。
Workspace::PreparedRename Workspace::PrepareRename(Writing& writing, std::vector<NameChange> changes, bool dry_run,
                                                    bool keep_dll_entry) {
    PreparedRename prepared{{std::move(changes), {}, main_thread_.Call(project::GetEditState), dry_run, keep_dll_entry, true}, {}, {}};
    // 参数、局部变量和程序集变量只有自己那一页会用到。
    const NameChange first = prepared.request.changes.front();
    const bool only_here = first.kind == NameKind::kParameter || first.kind == NameKind::kLocal ||
                           first.kind == NameKind::kAssemblyVar || first.kind == NameKind::kDllParameter;
    for (const Target& page : FindPages({})) {
        if (page.id.type == PageType::kForm || page.id.type == PageType::kPicture || page.id.type == PageType::kSound ||
            (only_here && !(page.id == first.page))) {
            continue;
        }
        std::string text = ReadRaw(page);
        const std::string folded = names::Fold(text);
        if (std::ranges::any_of(prepared.request.changes, [&](const NameChange& change) {
                return folded.find(names::Fold(change.old_name)) != std::string::npos;
            })) {
            prepared.request.pages.push_back({page.id, std::move(text)});
            prepared.names.push_back(page.name);
        }
    }
    if (!dry_run) {
        main_thread_.Call([] { return project::CheckWritable(), true; });  // 不能写入时不用做备份
        prepared.backup = writing.Backup();
        RequireIdle();
    }
    return prepared;
}

Workspace::Renamed Workspace::Summarize(Writing& writing, const PreparedRename& prepared, const project::RenameOutcome& outcome,
                                        const Target& page) {
    if (prepared.request.changes.front().kind != NameKind::kAssembly) {  // 改它的时候页名也变了
        std::vector<Writing::Touched> touched;
        for (std::size_t i = 0; i < prepared.request.pages.size(); ++i) {
            const project::PageId id = prepared.request.pages[i].id;
            touched.push_back({id, prepared.names[i],
                               id.type == PageType::kConstant ? std::string() : GbkToUtf8(outcome.texts[i])});
        }
        writing.Only(std::move(touched));
    }
    Renamed renamed;
    renamed.page = page.name;
    renamed.unclear = outcome.unclear;
    renamed.notes = outcome.notes;
    renamed.backup = prepared.backup;
    const std::vector<NameChange>& changes = prepared.request.changes;
    const NameChange& first = changes.front();
    const bool is_local = first.kind == NameKind::kParameter || first.kind == NameKind::kLocal;
    for (std::size_t i = 0; i < prepared.request.pages.size(); ++i) {
        std::string name = prepared.names[i];
        const bool here = prepared.request.pages[i].id == page.id;
        if (here && first.kind == NameKind::kAssembly) {
            name = GbkToUtf8(first.new_name);
            renamed.page = name;
        }
        if (outcome.counts[i] > 0) {
            renamed.pages.push_back({name, outcome.counts[i]});
        }
        // 常量页的提及行里长文本长度也换成字数。试运行时记录还是旧名称，所以按改名前的文字对应。
        const bool constants = prepared.request.pages[i].id.type == PageType::kConstant;
        std::string shown = constants ? ToText(prepared.request.dry_run ? prepared.request.pages[i].text : outcome.texts[i])
                                      : std::string();
        if (constants) {
            ShowTextLengths({prepared.request.pages[i].id, name}, shown);
        }
        int number = 0;
        int sub = -1;  // 现在是第几个子程序
        for (const std::string_view line : code_text::Lines(outcome.texts[i])) {
            ++number;
            sub += names::IsSubLine(line);
            if ((is_local && sub != first.index) || std::ranges::none_of(changes, [&](const NameChange& change) {
                    return names::Mentions(line, change.old_name);
                })) {
                continue;
            }
            if (++renamed.mentions_total <= kMentions) {
                std::string text = ToText(line);
                text.erase(0, std::min(text.find_first_not_of(' '), text.size()));
                if (constants) {
                    CopyTextLength(code_text::Lines(shown)[static_cast<std::size_t>(number) - 1], text);
                }
                renamed.mentions.push_back({name, number, std::move(text)});
            }
        }
    }
    return renamed;
}

Workspace::Renamed Workspace::Rename(const NameRef& what, const std::string& new_name, bool dry_run) {
    const std::string new_gbk = checks::Name(new_name);
    Writing writing(*this, {});
    for (int attempt = 0;; ++attempt) {
        RequireIdle();
        CheckSession();
        const Target page = FindPage(what.page);
        if (page.id.type == PageType::kForm || page.id.type == PageType::kPicture || page.id.type == PageType::kSound) {
            throw Problem("窗口、窗口组件、图片和声音不能用这个工具改名");
        }
        const std::string text = ToText(ReadRaw(page));
        const auto lines = code_text::Lines(text);
        const auto content = [&](const code_text::Item& item) { return JoinLines(lines, item.first_line, item.last_line); };

        // 有同名的（例如程序集变量和子程序）时，取 hash 相符的那一个。
        std::vector<Declaration> found = Declarations(text);
        std::erase_if(found, [&](const Declaration& each) {
            return code_text::AsciiLower(each.item.name) != code_text::AsciiLower(what.name);
        });
        if (found.empty()) {
            throw Problem("页面“" + what.page + "”里没有名为“" + what.name + "”的声明。可以用 search_code 查找它在哪一页");
        }
        const std::string wanted_hash = code_text::AsciiLower(what.hash);
        const auto match = std::ranges::find_if(found, [&](const Declaration& each) {
            return checks::Sha256(content(each.item)) == wanted_hash;
        });
        if (what.hash.empty() && found.size() > 1) {
            throw Problem("页面“" + what.page + "”里有 " + std::to_string(found.size()) + " 个“" + what.name +
                          "”，请带上 item_hash 说明是哪一个");
        }
        if (!what.hash.empty() && match == found.end()) {
            const code_text::Item& item = found.front().item;
            std::string shown = text;
            ShowTextLengths(page, shown);
            throw Conflict("“" + what.name + "”的内容已经变了，没有修改。下面是最新的内容和 item_hash，请确认后再决定",
                           {what.page, JoinLines(code_text::Lines(shown), item.first_line, item.last_line), checks::Sha256(content(item)), static_cast<int>(lines.size()), item.first_line},
                           true);
        }
        const Declaration declaration = match != found.end() ? *match : found.front();

        NameChange change{page.id, declaration.kind, declaration.index, 0, {}, new_gbk};
        std::string old_name(declaration.item.name);
        if (!what.member.empty()) {
            std::vector<Member> members = Members(declaration.kind, content(declaration.item));
            std::erase_if(members, [&](const Member& each) {
                return code_text::AsciiLower(each.name) != code_text::AsciiLower(what.member);
            });
            if (members.size() != 1) {
                const std::string kind = KindText(declaration.kind);
                throw Problem(kind.empty() ? "“" + what.name + "”没有成员，请去掉 member"
                                           : "“" + what.name + "”里" + (members.empty() ? "没有" : "有几个") + "名为“" + what.member + "”的" + kind);
            }
            change.kind = members.front().kind;
            change.member = members.front().index;
            old_name = members.front().name;
        }
        if (old_name == new_name) {
            throw Problem("它现在就叫“" + new_name + "”，不用改名");
        }
        change.old_name = checks::Gbk(old_name, "名称");
        CheckLibraries(main_thread_, change, page.is_class);

        const PreparedRename prepared = PrepareRename(writing, {change}, dry_run, true);
        project::RenameOutcome outcome;
        try {
            outcome = writing.Call([&] { return project::Rename(prepared.request); });
        } catch (const project::Error& error) {
            // 读完以后用户又改了工程。没有写入，在新内容上重来。
            if (error.reason != project::Error::Reason::kChanged) {
                throw;
            }
            if (attempt == kRetries) {
                throw project::Error(project::Error::Reason::kBusy, "用户正在不停地修改工程，没有修改。请稍后再试");
            }
            continue;
        }
        Renamed renamed = Summarize(writing, prepared, outcome, page);
        for (std::size_t i = 0; i < prepared.request.pages.size(); ++i) {
            if (!dry_run && prepared.request.pages[i].id == page.id) {
                const std::string after = ToText(outcome.texts[i]);
                renamed.item_hash = checks::Sha256(
                    JoinLines(code_text::Lines(after), declaration.item.first_line, declaration.item.last_line));
            }
        }
        return renamed;
    }
}

// ---------------------------------------------------------------- 修改声明时顺带改名

void Workspace::FindRenames(const Target& page, const std::string& page_text, ItemEdit& edit) {
    const auto lines = code_text::Lines(page_text);
    const std::string old_text = JoinLines(lines, edit.first_line, edit.last_line);
    const std::vector<Declaration> before = Declarations(old_text);
    const std::vector<Declaration> after = Declarations(edit.text);
    if (before.size() != 1 || after.size() != 1 || before[0].kind != after[0].kind) {
        return;  // 删掉了，或者拆成了几个，不算改名
    }
    const NameKind kind = before[0].kind;
    int index = 0;
    for (const Declaration& each : Declarations(page_text)) {
        index = each.item.first_line == edit.first_line ? each.index : index;
    }
    const std::string old_name(before[0].item.name);
    const std::string new_name(after[0].item.name);
    names::Pairs calls;
    if (old_name != new_name && !new_name.empty()) {
        edit.changes.push_back({page.id, kind, index, 0, checks::Gbk(old_name, "名称"), checks::Name(new_name)});
        calls[names::Fold(edit.changes.back().old_name)] = edit.changes.back().new_name;
    }
    const std::vector<Member> old_members = Members(kind, old_text);
    const std::vector<Member> new_members = Members(kind, edit.text);
    if (kind == NameKind::kDataType) {
        const std::vector<std::string> names = NamesOf(old_members, NameKind::kMember);
        for (auto& [from, to] : names::PairNames(names, NamesOf(new_members, NameKind::kMember))) {
            checks::Name(GbkToUtf8(to));
            const int member = static_cast<int>(std::ranges::find(names, from) - names.begin());
            edit.changes.push_back({page.id, NameKind::kMember, index, member, from, to});
        }
    }
    if (kind != NameKind::kSub) {
        return;
    }

    // 参数和局部变量只有这个子程序自己用。语句里还写着旧名称的，直接改成新的。
    names::Pairs variables;
    std::vector<std::string> kept;
    for (const Member& member : new_members) {
        std::string bad;
        kept.push_back(names::Fold(Utf8ToGbk(member.name, bad).value_or(std::string())));
    }
    for (const NameKind each : {NameKind::kParameter, NameKind::kLocal}) {
        for (auto& [from, to] : names::PairNames(NamesOf(old_members, each), NamesOf(new_members, each))) {
            const std::string folded = names::Fold(from);
            if (std::ranges::find(kept, folded) == kept.end()) {
                variables[folded] = to;
            }
        }
    }
    std::string bad;
    const std::optional<std::string> source = Utf8ToGbk(edit.text, bad);
    if ((calls.empty() && variables.empty()) || !source) {
        return;  // 有不能用 GBK 表示的字符时，写入前会说明是哪一行
    }
    std::vector<int> touched;
    const std::string replaced = names::ReplaceInCode(*source, calls, variables, &touched);

    // 新写的语句里用了旧名称，而外面正好有同名的变量，就分不清是忘了改还是要用外面那个。
    const auto new_lines = code_text::Lines(edit.text);
    const auto old_lines = code_text::Lines(old_text);
    std::erase_if(touched, [&](int number) {
        return std::ranges::find(old_lines, new_lines[static_cast<std::size_t>(number)]) != old_lines.end();
    });
    if (!touched.empty()) {
        std::string outer = page_text;
        for (const Target& each : FindPages({})) {
            outer += each.id.type == PageType::kGlobalVar ? ToText(ReadRaw(each)) : std::string();
        }
        for (const Declaration& each : Declarations(outer)) {
            const bool is_var = each.kind == NameKind::kAssemblyVar || each.kind == NameKind::kGlobalVar;
            if (is_var && variables.contains(names::Fold(checks::Gbk(each.item.name, "名称")))) {
                throw Problem("“" + std::string(each.item.name) + "”改了名，新写的第 " + std::to_string(touched.front() + 1) +
                              " 行还在用旧名称，而外面有同名的变量，分不清要用哪一个，没有修改。请在代码里写明确");
            }
        }
    }
    edit.text = GbkToUtf8(replaced);
}

bool Workspace::WriteRenamed(Writing& writing, const Target& page, const std::string& old_raw, const ItemEdit& edit,
                             bool dry_run, WriteResult& result, std::string& written) {
    const std::string old_text = ToText(old_raw);
    // 假设名称已经改好，看其余的改动能不能写入。
    std::string item = JoinLines(code_text::Lines(old_text), edit.first_line, edit.last_line);
    for (const NameChange& change : edit.changes) {
        CheckLibraries(main_thread_, change, page.is_class);
        item = ReplaceName(std::move(item), change.kind == NameKind::kMember ? ".成员 " : " ", GbkToUtf8(change.old_name),
                           GbkToUtf8(change.new_name));
    }
    const std::string base = Splice(old_text, edit.first_line, edit.last_line, item);
    project::PageChange plan;
    if (const std::string problem = code_text::PlanChange(
            page.id.type, base, Splice(old_text, edit.first_line, edit.last_line, edit.text), plan);
        !problem.empty()) {
        throw Problem(problem + "。没有修改");
    }
    if (!plan.head.empty()) {
        const std::string_view new_self =
            edit.changes.front().kind == NameKind::kAssembly ? std::string_view(edit.changes.front().new_name) : std::string_view();
        if (const std::string problem = main_thread_.Call([&] { return project::CheckPageHead(page.id, plan.head, new_self); });
            !problem.empty()) {
            throw Problem(problem + "。没有修改");
        }
    }

    PreparedRename prepared = PrepareRename(writing, edit.changes, dry_run, false);
    prepared.request.moves_last = std::ranges::any_of(plan.blocks.subs, [](const project::SubChange& sub) { return !sub.in_place && !sub.unchanged; });
    const auto here = static_cast<std::size_t>(
        std::ranges::find(prepared.request.pages, page.id, &project::RenamePage::id) - prepared.request.pages.begin());
    if (here == prepared.request.pages.size() || prepared.request.pages[here].text != old_raw) {
        return false;
    }
    project::RenameOutcome outcome;
    try {
        std::vector<std::string> notes;
        outcome = writing.Call([&] {
            project::GetIdentity();    // 不能访问时在碰撤销记录之前就抛出
            project::UndoPoint point;  // 改名和写入各提交一次，后一次失败时要一起退回
            project::RenameOutcome renamed = project::Rename(prepared.request);
            if (dry_run) {
                return renamed;
            }
            std::string& raw = renamed.texts[here];
            const std::string now = ToText(raw);
            const std::string wanted = Splice(now, edit.first_line, edit.last_line, edit.text);
            std::string problem;
            try {
                project::PageChange change;
                problem = code_text::PlanChange(page.id.type, now, wanted, change);
                if (problem.empty() && !change.empty()) {
                    std::string unused;
                    project::WriteResult outcome =
                        project::WritePage(page.id, raw, change, Utf8ToGbk(wanted, unused).value_or(std::string()));
                    if (outcome.matched) {
                        raw = std::move(outcome.text);
                        notes = std::move(outcome.notes);
                        if (outcome.step_added) {
                            project::JoinLastSteps();
                        }
                    } else {
                        problem = MismatchProblem(wanted, ToText(outcome.text));
                    }
                }
            } catch (...) {
                project::UndoRename(point, prepared.request.pages);
                throw;
            }
            if (!problem.empty()) {
                project::UndoRename(point, prepared.request.pages);
                throw Problem(problem + "。没有修改");
            }
            return renamed;
        });
        result.notes = std::move(notes);
    } catch (const project::Error& error) {
        if (error.reason != project::Error::Reason::kChanged) {
            throw;
        }
        return false;
    }
    result.backup = prepared.backup;
    result.renamed = Summarize(writing, prepared, outcome, page);
    written = dry_run ? Splice(old_text, edit.first_line, edit.last_line, edit.text) : ToText(outcome.texts[here]);
    return true;
}
