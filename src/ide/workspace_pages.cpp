// Workspace 的新建和删除页面，见 workspace.h。
#include "ide/checks.h"
#include "ide/code_text.h"
#include "ide/page_manager.h"
#include "ide/page_writer.h"
#include "ide/workspace.h"

#include <algorithm>
#include <climits>

using project::PageType;

namespace {

using Problem = Workspace::Problem;

constexpr char kInitializer[] = ".子程序 _初始化, , , 当基于本类的对象被创建后，此方法会被自动调用\n";
constexpr char kFinalizer[] = ".子程序 _销毁, , , 当基于本类的对象被销毁前，此方法会被自动调用\n";

bool HasWideSpace(std::string_view gbk) {
    for (std::size_t i = 0; i + 1 < gbk.size(); i += gbk[i] & 0x80 ? 2 : 1) {
        if (gbk[i] == '\xA1' && gbk[i + 1] == '\xA1') {
            return true;
        }
    }
    return false;
}

// 拼出新页的完整文本：换成指定的名称，类缺少初始化和销毁方法时补上。
std::string Compose(bool is_class, const std::string& name, std::string text) {
    std::erase(text, '\r');
    std::string rest;                // “.程序集”行里名称后面的部分
    std::string before_subs;         // 程序集变量
    std::string subs;
    bool has_initializer = false;
    bool has_finalizer = false;
    bool has_head = false;
    for (const std::string_view line : code_text::Lines(text)) {
        const auto items = code_text::Items(line);
        const bool is_declaration = !items.empty();
        if (!has_head && subs.empty() && (line.starts_with(".程序集 ") || line.starts_with(".版本 "))) {
            if (line.starts_with(".程序集 ")) {
                has_head = true;
                const auto comma = line.find(',');
                rest = comma == std::string_view::npos ? std::string() : std::string(line.substr(comma));
            }
            continue;
        }
        if (is_declaration && items[0].is_sub) {
            has_initializer = has_initializer || items[0].name == "_初始化";
            has_finalizer = has_finalizer || items[0].name == "_销毁";
        }
        std::string& part = subs.empty() && !(is_declaration && items[0].is_sub) ? before_subs : subs;
        part.append(line).append("\n");
    }
    if (is_class) {
        std::string required;
        required += has_initializer ? "" : std::string(kInitializer) + "\n\n";
        required += has_finalizer ? "" : std::string(kFinalizer) + "\n\n";
        subs.insert(0, required);
    }
    return ".程序集 " + name + rest + "\n" + before_subs + (subs.empty() ? "" : "\n") + subs;
}

// 整页的 SHA-256，算法和 workspace.cpp 里读页面时的一样。算不出来返回空：这时页面已经建好了，不能抛异常。
std::string PageHash(std::string_view gbk) {
    std::string text = GbkToUtf8(gbk);
    std::erase(text, '\r');
    try {
        return checks::Sha256(text);
    } catch (const std::exception&) {
        return {};
    }
}

// 新建或删除中途出了严重错误时，工程可能已经改了。照实说不确定，免得调用者以为没做成而直接重试。
template <class Work>
auto MayHaveChanged(const char* check, Work work) {
    try {
        return work();
    } catch (const project::Error& error) {
        using Reason = project::Error::Reason;
        if (error.reason != Reason::kFailed && error.reason != Reason::kDisabled) {
            throw;
        }
        throw project::Error(error.reason, std::string(error.what()) + "。" + check);
    }
}

}  // namespace

Workspace::WriteResult Workspace::AddPage(bool is_class, const std::string& name, const std::string& text) {
    const std::string gbk_name = checks::Name(name);
    const std::string source = Compose(is_class, name, text);
    const std::string head_line = source.substr(0, source.find('\n'));
    code_text::AssemblyHead parsed_head;
    if (const std::string problem = code_text::ParseAssemblyHead(head_line, parsed_head, 1); !problem.empty()) {
        throw Problem(problem + "。没有新建");
    }
    if (!is_class && !parsed_head.base.empty()) {
        throw Problem("普通程序集不能设置基类，只有类才有基类。没有新建");
    }
    if (!is_class && parsed_head.is_public) {
        throw Problem("普通程序集不能设为公开，只有类可以。没有新建");
    }
    const std::string head = head_line + "\n";
    // 和只有声明行的页比较，得到“全部是新增”的改动，顺便检查每一行能不能写入。
    project::PageChange plan;
    if (const std::string problem = code_text::PlanChange(PageType::kCode, head, source, plan); !problem.empty()) {
        throw Problem(problem + "。没有新建（行号按补全“.程序集”行和类的必需方法以后的代码算）");
    }
    const std::string base_gbk = checks::Gbk(parsed_head.base, "基类");
    const std::string remark_gbk = checks::Gbk(parsed_head.remark, "备注");
    const std::string body = "\r\n" + plan.vars.text + "\r\n" + plan.blocks.text;
    const std::string parse_head = code_text::FormatAssemblyHead(gbk_name, {}, parsed_head.is_public, remark_gbk, true);
    const std::string full_head = code_text::FormatAssemblyHead(gbk_name, base_gbk, parsed_head.is_public, remark_gbk, true);
    project::NewPage page{gbk_name, is_class, base_gbk, parsed_head.is_public, remark_gbk,
                          parse_head + body, full_head + body, plan.vars.added, plan.blocks.added};
    if (!plan.blocks.masked.empty() || HasWideSpace(page.source)) {
        throw Problem("新建时的代码里不能有被屏蔽的流程语句或全角空格，没有新建。请先不带 text 新建，再用 write_page 写入");
    }

    Writing writing(*this, {});
    RequireIdle();
    CheckSession();
    for (const Target& existing : FindPages({})) {
        if (code_text::AsciiLower(existing.name) == code_text::AsciiLower(name)) {
            throw Problem("已经有名为“" + existing.name + "”的页面，请换一个名称");
        }
    }
    if (const std::string problem = main_thread_.Call([&] {
            project::CheckWritable();
            return is_class && !base_gbk.empty() ? project::CheckNewClassBase(gbk_name, base_gbk) : std::string();
        });
        !problem.empty()) {
        throw Problem(problem + "。没有新建");
    }
    WriteResult result;
    result.backup = writing.Backup();
    RequireIdle();
    const project::AddResult added = MayHaveChanged(
        "页面有没有建出来不确定，重试前先用 list_pages 或请用户看程序树确认",
        [&] {
            return writing.Call([&] {
                project::GetIdentity();    // 不能访问时在碰撤销记录之前就抛出
                project::UndoPoint point;  // 新建和检查语句要合成一步，见 page_writer.h
                project::AddResult added = project::AddPage(page);
                if (added.matched) {
                    project::WriteResult checked = project::CheckNewPage(added.id, added.text);
                    added.text = std::move(checked.text);
                    result.notes = std::move(checked.notes);
                }
                return added;
            });
        });
    if (!added.matched) {
        throw Problem("IDE 没有按原样接受这些代码，没有新建。请先不带 text 新建，再用 write_page 写入，那时会指出是哪一行");
    }
    // 页面已经建好。直接用 IDE 交回来的内容算 hash，不再读一次：读的时候 IDE 忙，会被当成新建失败。
    result.hash = PageHash(added.text);
    writing.Only({{added.id, name, GbkToUtf8(added.text), is_class ? "类" : ""}});
    return result;
}

Workspace::WriteResult Workspace::DeletePage(const std::string& page, const std::string& base_hash) {
    Writing writing(*this, {});
    RequireIdle();
    CheckSession();
    const Target target = FindPage(page);
    if (target.id.type != PageType::kCode) {
        throw Problem("只能删除普通程序集和类，不能删除窗口、固定表和资源");
    }
    const PageText current = ReadPage(page, 1, INT_MAX);
    if (current.hash != code_text::AsciiLower(base_hash)) {
        throw Conflict("base_hash 和页面当前内容不一致，没有删除。请确认最新内容后再决定", ReadPage(page, 1, 1000), false);
    }
    std::string expected;
    for (const char c : checks::Gbk(current.text, "页面")) {
        expected += c == '\n' ? std::string("\r\n") : std::string(1, c);
    }
    main_thread_.Call([] { return project::CheckWritable(), true; });
    WriteResult result;
    result.backup = writing.Backup();
    RequireIdle();
    MayHaveChanged("页面有没有删掉不确定，重试前先用 list_pages 或请用户看程序树确认",
                   [&] { return main_thread_.Call([&] { return project::DeletePage(target.id, expected), true; }); });
    return result;
}
