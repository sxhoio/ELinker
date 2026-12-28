#include "ide/workspace.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <exception>
#include <map>
#include <system_error>
#include <tuple>

#include "export_tool.h"
#include "ide/checks.h"
#include "ide/code_text.h"
#include "ide/gbk.h"
#include "ide/page_writer.h"
#include "ide/project_save.h"
#include "ide/record_format.h"
#include "ide/record_store.h"
#include "line_regex.h"
#include "text.h"

using project::PageType;

namespace {

using Problem = Workspace::Problem;
using line_diff::Diff;

constexpr std::size_t kSnapshotLimit = 2 << 20;  // 全部快照最多占的字节数，最近一份总是保留
constexpr int kConflictLines = 1000;  // hash 对不上时，最多带上整页开头的这么多行
constexpr int kRetries = 3;

// 最近备份过的是哪一次打开。用户关掉再打开 AI 连接时 Workspace 会重建，不用因此再备份一份。
std::optional<project::Identity> g_backed_up;  // 和 Workspace 的 session_ 一样，持有写入锁时才用
// 恢复文件里是工程的哪个状态，同上。空表示说不准。
std::optional<project::ChangeMark> g_copied;  // 工程副本里的
std::optional<project::ChangeMark> g_kept;    // 副本加上代码文件夹里的

std::uint64_t KeyOf(project::PageId id) {
    return static_cast<std::uint64_t>(id.type) << 32 | id.object;
}

std::string WithoutReturns(std::string text) {
    std::erase(text, '\r');
    return text;
}

std::string Join(const std::vector<std::string_view>& lines, std::size_t first, std::size_t end) {
    std::string text;
    for (std::size_t i = first; i < end; ++i) {
        text += lines[i];
        text += '\n';
    }
    return text;
}

// 每一处 needle 开始的行号，互不重叠。
std::vector<int> FindLines(std::string_view text, std::string_view needle) {
    std::vector<int> lines;
    int line = 1;
    std::size_t counted = 0;
    for (std::size_t i = text.find(needle); i != std::string_view::npos; i = text.find(needle, i + needle.size())) {
        line += static_cast<int>(std::count(text.begin() + counted, text.begin() + i, '\n'));
        counted = i;
        lines.push_back(line);
    }
    return lines;
}

std::string LineList(const std::vector<int>& lines) {
    std::string text;
    for (std::size_t i = 0; i < lines.size() && i < 10; ++i) {
        text += (i ? "、" : "") + std::to_string(lines[i]);
    }
    return text + (lines.size() > 10 ? " 等" : "");
}

std::string ApplyEdits(std::string text, const std::vector<Workspace::Edit>& edits) {
    if (edits.empty()) {
        throw Problem("edits 不能为空");
    }
    for (std::size_t k = 0; k < edits.size(); ++k) {
        const std::string which = "第 " + std::to_string(k + 1) + " 组";
        const std::string old_text = WithoutReturns(edits[k].old_text);
        const std::string new_text = WithoutReturns(edits[k].new_text);
        if (old_text.empty()) {
            throw Problem(which + "的 old_text 是空的。整次修改都没有执行");
        }
        const std::vector<int> lines = FindLines(text, old_text);
        if (lines.empty()) {
            throw Problem(which + "的 old_text 在页面里找不到，整次修改都没有执行。请和 read_page 的内容核对，"
                                  "注意缩进、全角标点和左右引号；前面几组的修改已经算在内");
        }
        if (lines.size() > 1 && !edits[k].replace_all) {
            throw Problem(which + "的 old_text 出现了 " + std::to_string(lines.size()) + " 次（第 " + LineList(lines) +
                          " 行），整次修改都没有执行。请多带几行上下文让它唯一，或者把 replace_all 设为 true");
        }
        std::string result;
        std::size_t from = 0;
        for (std::size_t i = text.find(old_text); i != std::string::npos; i = text.find(old_text, from)) {
            result.append(text, from, i - from);
            result += new_text;
            from = i + old_text.size();
        }
        text = result.append(text, from);
    }
    return text;
}

Workspace::PageText PartOfPage(const std::string& page, std::string_view text, int start_line, int line_count) {
    const auto lines = code_text::Lines(text);
    const int total = static_cast<int>(lines.size());
    if (start_line < 1 || line_count < 1 || start_line > std::max(total, 1)) {
        throw Problem("行号超出范围：这一页共 " + std::to_string(total) + " 行，start_line 从 1 开始");
    }
    const auto first = static_cast<std::size_t>(start_line) - 1;
    const std::size_t end = std::min(first + static_cast<std::size_t>(line_count), lines.size());
    return {page, Join(lines, first, end), checks::Sha256(text), total, start_line};
}

// 常量、图片和声音有自己的工具，它们的 item_hash 和页面里的那一行算出来的不是一回事，不按声明读写。
void RejectRecordPage(project::PageType type) {
    if (type == project::PageType::kConstant) {
        throw Workspace::Problem("常量不按声明读写，读取请改用 read_constants，修改用 write_constants");
    }
    if (type == project::PageType::kPicture || type == project::PageType::kSound) {
        throw Workspace::Problem("图片和声音不按声明读写，请改用 list_resources 查看");
    }
}

// 按名称找一个声明，不区分英文大小写。
code_text::Item FindItem(std::string_view text, const std::string& page, const std::string& name,
                         std::optional<int> occurrence) {
    const std::string wanted = code_text::AsciiLower(name);
    std::vector<code_text::Item> found;
    std::vector<int> first_lines;
    for (const code_text::Item& item : code_text::Items(text)) {
        if (code_text::AsciiLower(item.name) == wanted) {
            found.push_back(item);
            first_lines.push_back(item.first_line);
        }
    }
    if (found.empty()) {
        throw Problem("页面“" + page + "”里没有名为“" + name + "”的声明。可以用 search_code 查找它在哪一页");
    }
    if (!occurrence && found.size() > 1) {
        throw Problem("页面“" + page + "”里有 " + std::to_string(found.size()) + " 个“" + name + "”，在第 " +
                      LineList(first_lines) + " 行。请用 occurrence 指定第几个，从 1 开始");
    }
    const int index = occurrence.value_or(1);
    if (index < 1 || index > static_cast<int>(found.size())) {
        throw Problem("occurrence 超出范围：这样的声明只有 " + std::to_string(found.size()) + " 个");
    }
    return found[static_cast<std::size_t>(index) - 1];
}

// 一个声明的完整内容。
Workspace::PageText ItemText(std::string_view text, const std::string& page, const code_text::Item& item) {
    const auto lines = code_text::Lines(text);
    const std::string content =
        Join(lines, static_cast<std::size_t>(item.first_line) - 1, static_cast<std::size_t>(item.last_line));
    return {page, content, checks::Sha256(content), static_cast<int>(lines.size()), item.first_line};
}

// 按行修改，行号从 1 数起。
std::string ApplyLineEdits(std::string_view text, std::vector<Workspace::LineEdit> edits) {
    if (edits.empty()) {
        throw Problem("lines 不能为空");
    }
    const auto lines = code_text::Lines(text);
    const int count = static_cast<int>(lines.size());
    const auto name = [](const Workspace::LineEdit& edit) {
        return "start=" + std::to_string(edit.start) + "、end=" + std::to_string(edit.end) + " 这一组";
    };
    // 插入点相同的几组保持给出的先后。
    // 用插入排序：最多一百来组，std::ranges::stable_sort 要多占 2 KB。
    for (auto each = edits.begin(); each != edits.end(); ++each) {
        const auto place = std::upper_bound(edits.begin(), each, *each, [](const auto& a, const auto& b) {
            return a.start != b.start ? a.start < b.start : a.end < b.end;
        });
        std::rotate(place, each, each + 1);
    }
    std::string result;
    int next = 1;  // 下一个还没处理的行
    for (std::size_t i = 0; i < edits.size(); ++i) {
        const Workspace::LineEdit& edit = edits[i];
        if (edit.start < 1 || edit.start > count + 1 || edit.end < edit.start - 1 || edit.end > count) {
            throw Problem(name(edit) + "超出范围：这个声明共 " + std::to_string(count) +
                          " 行，行号从它的第一行数起为 1；插入时 end 要比 start 小 1");
        }
        if (edit.start < next) {
            throw Problem(name(edit) + "和前一组重叠。行号都以修改前为准，各组不能重叠");
        }
        std::string replacement = WithoutReturns(edit.text);
        if (replacement.empty() && edit.end < edit.start) {
            throw Problem(name(edit) + "是插入，但 text 是空的");
        }
        result += Join(lines, static_cast<std::size_t>(next) - 1, static_cast<std::size_t>(edit.start) - 1);
        if (!replacement.empty() && !replacement.ends_with('\n')) {
            replacement += '\n';
        }
        result += replacement;
        next = edit.end + 1;
    }
    return result + Join(lines, static_cast<std::size_t>(next) - 1, lines.size());
}

// 去掉 IDE 复制时会带上的“.版本 2”和它后面的空行。
std::string WithoutVersion(std::string text) {
    if (text.starts_with(".版本 ")) {
        text.erase(0, text.find('\n') == std::string::npos ? text.size() : text.find('\n') + 1);
        text.erase(0, std::min(text.find_first_not_of('\n'), text.size()));
    }
    return text;
}

// IDE 的存盘函数只认系统代码页的路径，长度也有限。表示不了时用文件夹的短路径，还是不行就返回空串。
std::string NarrowPath(const std::filesystem::path& folder, const std::wstring& name) {
    wchar_t short_folder[MAX_PATH] = {};
    if (GetShortPathNameW(folder.c_str(), short_folder, MAX_PATH) >= MAX_PATH) {
        short_folder[0] = 0;
    }
    for (const std::wstring& each : {folder.wstring(), std::wstring(short_folder)}) {
        const std::wstring path = each + L"\\" + name;
        char narrow[MAX_PATH] = {};
        wchar_t back[MAX_PATH] = {};
        if (!each.empty() && WideCharToMultiByte(CP_ACP, 0, path.c_str(), -1, narrow, MAX_PATH, nullptr, nullptr) &&
            MultiByteToWideChar(CP_ACP, 0, narrow, -1, back, MAX_PATH) && path == back) {
            return narrow;
        }
    }
    return {};
}

std::filesystem::path PathOf(const std::string& gbk) {
    return FromUtf8(GbkToUtf8(gbk));
}

// 列出全部的页，窗口也在内，不带文字。
std::vector<recovery::Page> ListRecoveryPages(const std::vector<project::Page>& pages) {
    std::vector<recovery::Page> listed;
    for (const project::Page& page : pages) {
        if (page.id.type == PageType::kPicture || page.id.type == PageType::kSound) {
            continue;
        }
        const std::string name = page.name.empty() ? project::FixedPageName(page.id.type) : GbkToUtf8(page.name);
        std::string note = page.is_class ? "类" : "";
        if (const auto form = std::ranges::find_if(pages, [&](const project::Page& each) {
                return page.id.type == PageType::kCode && page.peer != 0 && each.id == project::PageId{PageType::kForm, page.peer};
            }); form != pages.end()) {
            note = "窗口“" + GbkToUtf8(form->name) + "”的程序集，不用新建，给窗口绑定事件时会自动建好";
        }
        listed.push_back({KeyOf(page.id), name, note, page.id.type != PageType::kForm, {}});
    }
    return listed;
}

// 在 catch 里调用：改动没能记进恢复文件的原因。
std::string WhyMissed() {
    try {
        throw;
    } catch (const project::Error& error) {
        if (error.reason != project::Error::Reason::kBusy) {
            return error.what();
        }
    } catch (const Problem& problem) {
        return problem.what();
    } catch (...) {
    }
    return "易语言正忙，没能读取工程";
}

std::string LineAt(std::string_view text, int line) {
    return "“" + std::string(code_text::Lines(text)[static_cast<std::size_t>(line) - 1]) + "”";
}

// 参与比较的行：去掉缩进和空行。
std::vector<code_text::BodyLine> CodeLines(std::string_view text) {
    std::vector<code_text::BodyLine> lines;
    int number = 0;
    for (std::string_view line : code_text::Lines(text)) {
        ++number;
        const auto first = line.find_first_not_of(" \t\r");
        if (first != std::string_view::npos) {
            lines.push_back({std::string(line.substr(first, line.find_last_not_of(" \t\r") - first + 1)), number});
        }
    }
    return lines;
}

// IDE 会自己补上的流程分支和结束语句。
bool IsFlowClosing(std::string_view line) {
    constexpr std::string_view kClosing[] = {".否则",       ".如果结束",   ".如果真结束", ".默认",      ".判断结束",
                                             ".判断循环尾", ".循环判断尾", ".计次循环尾", ".变量循环尾"};
    return std::ranges::any_of(kClosing, [&](std::string_view word) { return line.starts_with(word); });
}

// 流程缺少结束语句时，IDE 多半不补，而是把开头那一行当成普通命令：“.如果真 (甲)”变成“如果真 (甲)”，“.判断开始 (甲)”变成“判断 (甲)”。
bool IsFlowDropped(std::string_view wanted, std::string_view actual) {
    constexpr std::string_view kOpening[] = {".如果", ".判断", ".循环判断首", ".计次循环首", ".变量循环首"};
    const auto trim = [](std::string_view line) { return line.substr(std::min(line.find_first_not_of(" \t"), line.size())); };
    return std::ranges::any_of(kOpening, [&](std::string_view word) {
        return trim(wanted).starts_with(word) && trim(actual).starts_with(word.substr(1));
    });
}

}  // namespace

// IDE 得到的整页 actual 和要写的 wanted 不一样时，说明差在哪里。不放在匿名命名空间里，单元测试直接调用。
std::string MismatchProblem(std::string_view wanted, std::string_view actual) {
    const std::string begin = "IDE 没有按原样接受这次修改，已经恢复成原来的内容。";
    const std::vector<code_text::BodyLine> x = CodeLines(wanted);
    const std::vector<code_text::BodyLine> y = CodeLines(actual);

    // 要写的行都按顺序还在时，多出来的就是 IDE 补的。
    std::size_t matched = 0;
    std::size_t where = 0;  // 第一处补在 x 的哪一行前面
    std::vector<const code_text::BodyLine*> added;
    for (const code_text::BodyLine& line : y) {
        if (matched < x.size() && code_text::SameCode(x[matched].text, line.text)) {
            ++matched;
            continue;
        }
        if (added.empty()) {
            where = matched;
        }
        added.push_back(&line);
    }
    if (matched == x.size() && !added.empty()) {
        std::string message = begin;
        message += where < x.size() ? "从要写的整页第 " + std::to_string(x[where].line) + " 行之前开始不同"
                                    : std::string("要写的内容末尾之后开始不同");
        message += "：IDE 在这里自动补了“" + added.front()->text + "”（IDE 得到的整页第 " +
                   std::to_string(added.front()->line) + " 行）";
        if (added.size() > 1) {
            message += "，一共补了 " + std::to_string(added.size()) + " 行";
        }
        if (std::ranges::any_of(added, [](const auto* line) { return IsFlowClosing(line->text); })) {
            message += "。很可能是流程缺少结束语句，请补全后再写";
        }
        return message;
    }

    // 只差空行时上面看不出来。
    const auto [line, actual_line] = code_text::FirstDifference(wanted, actual);
    if (line != 0) {
        std::string message = begin + "从要写的整页第 " + std::to_string(line) + " 行开始不同：应为" + LineAt(wanted, line) + "，";
        if (actual_line == 0) {
            return message + "IDE 得到的内容到这里就结束了";
        }
        message += "IDE 得到的是" + LineAt(actual, actual_line);
        if (IsFlowDropped(code_text::Lines(wanted)[static_cast<std::size_t>(line) - 1],
                          code_text::Lines(actual)[static_cast<std::size_t>(actual_line) - 1])) {
            message += "，没有当成流程语句。很可能是它或它里面的流程缺少结束语句，请补全后再写";
        }
        return message;
    }
    if (actual_line != 0) {
        return begin + "要写的内容末尾之后开始不同：IDE 得到的整页第 " + std::to_string(actual_line) + " 行多了" +
               LineAt(actual, actual_line);
    }
    return begin + "没能找出是哪一行不同，请读取这一页核对后再写";
}

// ---------------------------------------------------------------- 找页

std::vector<Workspace::Target> Workspace::FindPages(const std::string& pattern) {
    std::vector<Target> found;
    for (const project::Page& page : main_thread_.Call(project::ListPages)) {
        std::string name = page.name.empty() ? project::FixedPageName(page.id.type) : GbkToUtf8(page.name);
        if (pattern.empty() || code_text::MatchWildcard(pattern, name)) {
            found.push_back({page.id, std::move(name), page.is_class});
        }
    }
    return found;
}

Workspace::Target Workspace::FindPage(const std::string& name) {
    std::vector<Target> found = FindPages({});
    std::erase_if(found, [&](const Target& page) { return page.name != name; });
    if (found.empty()) {
        throw Problem("没有名为“" + name + "”的页面。请用 list_pages 查看全部页面，名称要完全一致");
    }
    // 程序集排在前面，所以和窗口或固定表重名时取程序集。
    if (found.size() > 1 && found[1].id.type == PageType::kCode) {
        throw Problem("有几个程序集都叫“" + name + "”，无法确定是哪一个。请让用户先改名");
    }
    return found.front();
}

std::string Workspace::ReadRaw(const Target& page) {
    return main_thread_.Call([&] { return project::ReadPage(page.id); });
}

// ---------------------------------------------------------------- 读取

std::map<int, std::size_t> Workspace::ShowTextLengths(const Target& page, std::string& text,
                                                      std::vector<project::Record>* constants) {
    if (page.id.type != PageType::kConstant || text.find("<文本长度: ") == std::string::npos) {
        return {};  // 没有长文本时不用取记录
    }
    std::vector<project::Record> read;
    try {
        read = main_thread_.Call(project::ReadConstants);
    } catch (const std::exception&) {
        if (constants) {
            throw;  // 搜索要用正文，不能漏掉了又不说
        }
        return {};  // 读不到原值时保留 IDE 的数
    }
    std::map<int, std::size_t> lines = record_format::ShowTextLengths(text, read);
    if (constants) {
        *constants = std::move(read);
    }
    return lines;
}

Workspace::PageText Workspace::ShownPart(const Target& target, const std::string& page, const std::string& text,
                                         int start_line, int line_count) {
    std::string shown = text;
    ShowTextLengths(target, shown);
    PageText part = PartOfPage(page, shown, start_line, line_count);
    part.hash = checks::Sha256(text);  // hash 按 IDE 的原文
    return part;
}

void Workspace::CheckPageHash(const Target& target, const std::string& page, const std::string& text,
                              const std::string& base_hash) {
    if (checks::Sha256(text) != code_text::AsciiLower(base_hash)) {
        throw Conflict("这一页的内容已经变了，没有修改。下面是最新的内容和 hash，请在它上面重新修改",
                       ShownPart(target, page, text, 1, kConflictLines), false);
    }
}

Workspace::PageList Workspace::ListPages(const std::string& filter) {
    PageList list;
    list.project_path = GbkToUtf8(main_thread_.Call(project::GetState).path);
    const std::vector<Target> pages = FindPages(filter);
    // 只数行，不取全文：大工程取全部页的文本要几十毫秒。数行很快（大工程 90 页共约 4 毫秒），
    // 一次在主线程数完，省掉每页往返一次的排队时间。
    const std::vector<int> rows = main_thread_.Call([&] {
        std::vector<int> counted;
        for (const Target& page : pages) {
            counted.push_back(page.id.type == PageType::kForm ? 0 : project::CountRows(page.id));
        }
        return counted;
    });
    for (std::size_t i = 0; i < pages.size(); ++i) {
        list.pages.push_back({pages[i].name, pages[i].id.type, pages[i].is_class, rows[i]});
    }
    return list;
}

Workspace::SearchResult Workspace::Search(const SearchOptions& options) {
    std::vector<std::string> patterns = options.patterns;
    if (patterns.empty() || patterns.size() > 16) {
        throw Problem("patterns 要有 1 到 16 个文本");
    }
    for (std::string& pattern : patterns) {
        if (pattern.empty() || pattern.find_first_of("\r\n") != std::string::npos) {
            throw Problem("patterns 里的文本不能为空，也不能跨行");
        }
        if (options.case_insensitive && !options.regex) {
            pattern = code_text::AsciiLower(pattern);
        }
    }
    std::optional<LineRegex> regex;
    if (options.regex) {
        try {
            regex.emplace(patterns, options.case_insensitive);
        } catch (const LineRegex::Error& error) {
            throw Problem(error.what());
        }
    }
    // 页的原始文本是 GBK。先在上面直接找，确实可能命中的页才转成 UTF-8。按字节找只会多不会漏。
    std::vector<std::string> raw_patterns;
    for (const std::string& pattern : patterns) {
        std::string bad;
        if (const std::optional<std::string> gbk = Utf8ToGbk(pattern, bad); gbk && !options.regex) {
            raw_patterns.push_back(options.case_insensitive ? code_text::AsciiLower(*gbk) : *gbk);
        }
    }
    // text 里命中的行号 → 命中的文本。columns 不为空时给出每行最靠前的命中处是第几个字。
    const auto find = [&](const std::string& text, std::map<int, int>* columns) {
        std::map<int, std::vector<int>> hits;
        if (regex) {
            try {
                hits = regex->Find(text, columns);
            } catch (const LineRegex::Error& error) {
                throw Problem(error.what());
            }
            return hits;
        }
        const std::string lowered = options.case_insensitive ? code_text::AsciiLower(text) : std::string();
        return code_text::FindInLines(options.case_insensitive ? lowered : text, patterns, columns);
    };
    SearchResult result{{}, 0};
    for (const Target& page : FindPages(options.page)) {
        if (page.id.type == PageType::kForm) {
            continue;
        }
        const std::string raw = ReadRaw(page);
        const std::string folded = options.case_insensitive ? code_text::AsciiLower(raw) : std::string();
        const std::string_view haystack = options.case_insensitive ? folded : raw;
        // 常量页里长文本只显示长度，正文要另外读。
        static const std::string kLongMark = ToGbk(L"<文本长度");
        const bool has_long = page.id.type == PageType::kConstant && raw.find(kLongMark) != std::string::npos;
        if (!regex && !has_long &&
            std::ranges::none_of(raw_patterns, [&](const std::string& each) { return haystack.find(each) != haystack.npos; })) {
            continue;
        }
        std::string text = WithoutReturns(GbkToUtf8(raw));
        std::vector<project::Record> constants;
        std::map<int, std::size_t> long_lines;  // 常量页的行号 → 长文本在 constants 里的下标
        if (has_long) {
            long_lines = ShowTextLengths(page, text, &constants);  // 匹配和显示用同一份文字
        }
        std::map<int, std::vector<int>> hits = find(text, nullptr);  // 行号 → 命中的文本
        std::map<int, Match::LongText> bodies;                       // 常量页的行号 → 正文里的命中
        for (const auto& [row, index] : long_lines) {
            record_format::Record record;
            record_format::Split(PageType::kConstant, constants[index].content, record);
            const std::string body = WithoutReturns(GbkToUtf8(record_format::ValueOf(record)));
            std::map<int, int> columns;
            const std::map<int, std::vector<int>> found = find(body, &columns);
            if (found.empty()) {
                continue;
            }
            const int first = found.begin()->first;
            const std::string_view body_line = code_text::Lines(body)[static_cast<std::size_t>(first) - 1];
            bodies[row] = {GbkToUtf8(record.name), first,
                           code_text::Excerpt(body_line, static_cast<std::size_t>(columns[first])),
                           static_cast<int>(found.size())};
            std::vector<int>& matched = hits[row];
            for (const auto& [line, which] : found) {
                matched.insert(matched.end(), which.begin(), which.end());
            }
            std::ranges::sort(matched);
            matched.erase(std::unique(matched.begin(), matched.end()), matched.end());
        }
        if (hits.empty()) {
            continue;
        }
        const auto lines = code_text::Lines(text);
        const auto items = code_text::Items(text);
        for (auto& [line, matched] : hits) {
            const int index = result.total++;
            if (index < options.offset || index >= options.offset + options.limit) {
                continue;
            }
            Match match{page.name, line, {}, std::move(matched), std::max(line - options.context, 1), {}};
            const int last = std::min(line + options.context, static_cast<int>(lines.size()));
            for (int i = match.first_line; i <= last; ++i) {
                match.lines.emplace_back(lines[static_cast<std::size_t>(i) - 1]);
            }
            const auto next = std::ranges::upper_bound(items, line, {}, &code_text::Item::first_line);
            if (next != items.begin() && std::prev(next)->is_sub) {
                match.sub = std::prev(next)->name;
            }
            if (const auto body = bodies.find(line); body != bodies.end()) {
                match.long_text = std::move(body->second);
            }
            result.matches.push_back(std::move(match));
        }
    }
    return result;
}

Workspace::PageText Workspace::ReadPage(const std::string& page, int start_line, int line_count) {
    const Target target = FindPage(page);
    return ShownPart(target, page, WithoutReturns(GbkToUtf8(ReadRaw(target))), start_line, line_count);
}

Workspace::PageText Workspace::ReadItem(const std::string& page, const std::string& name, std::optional<int> occurrence) {
    const Target target = FindPage(page);
    RejectRecordPage(target.id.type);
    const std::string text = WithoutReturns(GbkToUtf8(ReadRaw(target)));
    return ItemText(text, page, FindItem(text, page, name, occurrence));
}

// ---------------------------------------------------------------- 写入

void Workspace::RequireIdle() const {
    // 交给主线程的工作在模态框打开时会一直等，写入不等，直接告诉调用者。
    if (!IsWindowEnabled(ide_window_)) {
        throw project::Error(project::Error::Reason::kBusy, "IDE 正开着对话框，没有修改。请关掉后重试");
    }
    // 每一种写入在动手前都会到这里，紧接着的那次 Call 就是写入。
    RequestScope::ConfirmNextCall();
}

Workspace::WriteResult Workspace::Write(const std::string& name, bool dry_run,
                                        FunctionRef<std::string(const Target&, const std::string&)> change,
                                        std::string* written, const ItemEdit* item) {
    Writing writing(*this, {});
    WriteResult result;
    for (int attempt = 0;; ++attempt) {
        RequireIdle();
        CheckSession();
        const Target page = FindPage(name);
        const std::string old_raw = ReadRaw(page);
        const std::string old_text = WithoutReturns(GbkToUtf8(old_raw));
        const std::string new_text = change(page, old_text);
        if (item && !item->changes.empty()) {
            if (WriteRenamed(writing, page, old_raw, *item, dry_run, result, *written)) {
                result.hash = checks::Sha256(*written);
                result.hunks = Diff(old_text, *written);
                return result;
            }
            if (attempt == kRetries) {
                throw project::Error(project::Error::Reason::kBusy, "用户正在不停地修改工程，没有修改。请稍后再试");
            }
            continue;
        }

        project::PageChange plan;
        if (const std::string problem = code_text::PlanChange(page.id.type, old_text, new_text, plan); !problem.empty()) {
            throw Problem(problem + "。没有修改");
        }
        if (!plan.head.empty()) {
            if (const std::string problem = main_thread_.Call([&] { return project::CheckPageHead(page.id, plan.head); });
                !problem.empty()) {
                throw Problem(problem + "。没有修改");
            }
        }
        if (const bool same = plan.empty(); dry_run || same) {
            const std::string& text = same ? old_text : new_text;
            result.hash = checks::Sha256(text);
            result.hunks = Diff(old_text, text);
            if (written) {
                *written = text;
            }
            return result;
        }
        std::string unused;
        const std::string wanted = Utf8ToGbk(new_text, unused).value_or(std::string());

        main_thread_.Call([] { return project::CheckWritable(), true; });  // 不能写入时不用做备份
        if (std::string backup = writing.Backup(); !backup.empty()) {
            result.backup = std::move(backup);
        }
        RequireIdle();
        project::WriteResult outcome;
        try {
            outcome = writing.Call([&] { return project::WritePage(page.id, old_raw, plan, wanted); });
        } catch (const project::Error& error) {
            // 读完以后用户又改了这一页。没有写入，在新内容上重来。
            if (error.reason != project::Error::Reason::kChanged) {
                throw;
            }
            if (attempt == kRetries) {
                throw project::Error(project::Error::Reason::kBusy, "用户正在不停地修改这一页，没有修改。请稍后再试");
            }
            continue;
        }
        const std::string actual = WithoutReturns(GbkToUtf8(outcome.text));
        if (!outcome.matched) {
            throw Problem(MismatchProblem(new_text, actual));
        }
        writing.Only({{page.id, page.name, GbkToUtf8(outcome.text)}});
        result.hash = checks::Sha256(actual);
        result.notes = std::move(outcome.notes);
        result.hunks = Diff(old_text, actual);
        if (actual == old_text) {  // IDE 排版以后和原来一样，什么也没改，不留快照
            if (written) {
                *written = actual;
            }
            return result;
        }
        result.snapshot_id = std::to_string(next_snapshot_++);
        snapshots_.push_back({result.snapshot_id, page.id, old_raw});
        std::size_t bytes = 0;
        for (const Snapshot& snapshot : snapshots_) {
            bytes += snapshot.text.size();
        }
        while (snapshots_.size() > 1 && bytes > kSnapshotLimit) {
            bytes -= snapshots_.front().text.size();
            snapshots_.pop_front();
        }
        if (written) {
            *written = actual;
        }
        return result;
    }
}

Workspace::WriteResult Workspace::WriteItem(const ItemRef& ref, bool dry_run,
                                            FunctionRef<std::string(const std::string&)> change) {
    PageText before;
    std::string page_text;
    ItemEdit edit;
    WriteResult result = Write(ref.page, dry_run, [&](const Target& page, const std::string& text) {
        RejectRecordPage(page.id.type);
        const code_text::Item item = FindItem(text, ref.page, ref.name, ref.occurrence);
        before = ItemText(text, ref.page, item);
        if (before.hash != code_text::AsciiLower(ref.hash)) {
            throw Conflict("“" + ref.name + "”的内容已经变了，没有修改。下面是最新的内容和 item_hash，请在它上面重新修改",
                           before, true);
        }
        const auto lines = code_text::Lines(text);
        std::string changed = code_text::NarrowSpaces(before.text, change(before.text));
        if (!changed.empty() && !changed.ends_with('\n')) {
            changed += '\n';
        }
        edit = {item.first_line, item.last_line, std::move(changed), {}};
        FindRenames(page, text, edit);
        auto begin = static_cast<std::size_t>(item.first_line) - 1;
        auto end = static_cast<std::size_t>(item.last_line);
        if (edit.text.empty()) {
            // 整个删掉时，后面的空行也一起去掉，否则会变成前一个子程序末尾的空行。
            const auto blank = [&](std::size_t i) { return lines[i].find_first_not_of(' ') == std::string_view::npos; };
            while (end < lines.size() && blank(end)) {
                ++end;
            }
            if (end == lines.size() && begin > 0 && blank(begin - 1)) {
                --begin;  // 删的是最后一个，和前一个之间的分隔也不要了
            }
        }
        return Join(lines, 0, begin) + edit.text + Join(lines, end, lines.size());
    }, &page_text, &edit);

    // 前面的内容没有动，所以改完的声明还从原来那一行开始。改名也没关系。
    std::string after;
    // 删掉时，下一个声明会挪到这一行上，不能把它当成改完的结果。
    for (const code_text::Item& item : code_text::Items(page_text)) {
        if (!edit.text.empty() && item.first_line == before.start_line) {
            after = ItemText(page_text, ref.page, item).text;
            result.item_hash = checks::Sha256(after);
        }
    }
    // 只有在原处换成一个声明时，行号才能从它的第一行数起；换成几个或者删掉时，给出整页的差异。
    // 改名时同一页别处的引用也会变，那些在 renamed 里说明。
    if (const std::vector<Hunk> hunks = Diff(before.text, after); result.renamed || hunks.size() == result.hunks.size()) {
        result.hunks = hunks;
    }
    return result;
}

Workspace::WriteResult Workspace::ReplaceItem(const ItemRef& item, const std::string& text, bool dry_run) {
    return WriteItem(item, dry_run, [&](const std::string&) { return WithoutVersion(WithoutReturns(text)); });
}

Workspace::WriteResult Workspace::EditItem(const ItemRef& item, const std::vector<LineEdit>& edits, bool dry_run) {
    return WriteItem(item, dry_run, [&](const std::string& old_text) { return ApplyLineEdits(old_text, edits); });
}

Workspace::WriteResult Workspace::EditPage(const std::string& page, const std::vector<Edit>& edits, bool dry_run) {
    return Write(page, dry_run, [&](const Target& target, const std::string& old_text) {
        // 常量页反正不能这样改。old_text 按 read_page 显示的文字找，照旧得到“请改用 write_constants”。
        std::string shown = old_text;
        ShowTextLengths(target, shown);
        return code_text::NarrowSpaces(old_text, ApplyEdits(std::move(shown), edits));
    });
}

Workspace::WriteResult Workspace::WritePage(const std::string& page, const std::string& base_hash, const std::string& text,
                                            bool dry_run) {
    return Write(page, dry_run, [&](const Target& target, const std::string& old_text) {
        CheckPageHash(target, page, old_text, base_hash);
        return code_text::NarrowSpaces(old_text, WithoutVersion(WithoutReturns(text)));
    });
}

Workspace::WriteResult Workspace::RestorePage(const std::string& page, const std::string& base_hash,
                                              const std::string& snapshot_id) {
    return Write(page, false, [&](const Target& target, const std::string& old_text) {
        const auto found = std::find_if(snapshots_.rbegin(), snapshots_.rend(), [&](const Snapshot& snapshot) {
            return snapshot.page == target.id && (snapshot_id.empty() || snapshot.id == snapshot_id);
        });
        if (found == snapshots_.rend()) {
            throw Problem(snapshot_id.empty() ? "这一页没有可以恢复的快照。快照只保存在内存里，重新打开工程或太旧时会丢弃"
                                              : "这一页没有编号为“" + snapshot_id + "”的快照，它可能已经因为太旧被丢弃");
        }
        CheckPageHash(target, page, old_text, base_hash);
        return WithoutReturns(GbkToUtf8(found->text));
    });
}

std::string Workspace::Modify(const std::string& what, const std::function<bool()>& work) {
    Writing writing(*this, what);
    RequireIdle();
    CheckSession();
    main_thread_.Call([] { return project::CheckWritable(), true; });  // 不能写入时不用做备份
    std::string backup = writing.Backup();
    RequireIdle();
    if (!work()) {
        writing.Unchanged();
    }
    return backup;
}

// ---------------------------------------------------------------- 工程备份

// 换了工程，或者重新打开过，旧快照就不能再用，也要重新备份。
void Workspace::CheckSession() {
    if (session_ && *session_ != main_thread_.Call(project::GetIdentity)) {
        session_.reset();
        snapshots_.clear();
    }
}

Workspace::Writing::Writing(Workspace& workspace, std::string beyond_text)
    : workspace_(workspace), lock_(workspace.write_mutex_), beyond_text_(std::move(beyond_text)),
      exceptions_(std::uncaught_exceptions()) {}

Workspace::Writing::~Writing() {
    if (!started_ || std::uncaught_exceptions() > exceptions_) {
        return;  // 没有写，或者没写成
    }
    // 不等到下次写入：接下来编译时也可能出错。写入已经成功，这里出错不能报告成失败，由 recovery::Warning 说明。
    try {
        if (!KeepOnly()) {
            workspace_.UpdateRecovery(beyond_text_);
        }
    } catch (...) {
        recovery::Missed(WhyMissed());
    }
}

// 只补这次动到的页。做不到时返回 false：说不准别的页变没变，或者该换副本了。
bool Workspace::Writing::KeepOnly() {
    if (!only_ || !after_ || g_kept != before_ || after_->encrypted ||
        recovery::Due(workspace_.session_->number, false, true)) {
        return false;
    }
    std::vector<recovery::Page> pages;
    for (Touched& page : *only_) {
        pages.push_back({KeyOf(page.id), page.name, page.note, true,
                         page.text.empty() ? workspace_.ReadTextPage(page.id) : std::move(page.text)});
    }
    recovery::CheckSaved(workspace_.session_->number, saving_);
    recovery::Changed(beyond_text_);
    if (!recovery::Keep(pages, false)) {
        return false;
    }
    g_kept = after_;
    return true;
}

std::string Workspace::Writing::Backup() {
    Workspace& workspace = workspace_;
    std::optional<project::Identity>& session = workspace.session_;
    if (!session && g_backed_up && *g_backed_up == workspace.main_thread_.Call(project::GetIdentity)) {
        session = g_backed_up;
    }
    std::filesystem::path path;
    if (session) {
        workspace.UpdateRecovery({});
    } else {
        try {
            session = g_backed_up = workspace.CopyProject(recovery::Kind::kFirst, path);
        } catch (const Problem& problem) {
            throw Problem("写入前要先备份工程，但备份没有写成功，所以没有修改。原因：" + std::string(problem.what()) +
                          "。备份文件夹：" + ToUtf8(workspace.backup_folder_.wstring()));
        }
    }
    started_ = true;
    return ToUtf8(path.wstring());
}

void Workspace::UpdateRecovery(const std::string& beyond_text) {
    const auto look = [&] {
        const auto [identity, mark, saving] = main_thread_.Call([] {
            const project::Identity identity = project::GetIdentity();
            return std::tuple(identity, project::GetChangeMark(), project::GetSaveMark());
        });
        if (identity != *session_) {
            throw project::Error(project::Error::Reason::kBusy, "用户刚刚打开了别的工程，没有修改。请重新读取后再试");
        }
        recovery::CheckSaved(identity.number, saving);
        return mark;
    };
    const project::ChangeMark now = look();
    const bool changed = !beyond_text.empty() || g_kept != now;
    if (changed) {
        recovery::Changed(beyond_text);
    }
    if (recovery::Due(session_->number, now.encrypted, changed)) {
        try {
            std::filesystem::path path;
            CopyProject(recovery::Kind::kRecovery, path);
            return;
        } catch (const project::Error& error) {
            using Reason = project::Error::Reason;
            if (error.reason != Reason::kFailed && error.reason != Reason::kUnsupported) {
                throw;
            }
            recovery::Postpone(error.what());
        } catch (const Problem& problem) {
            // 多半是磁盘满了。打开工程后的第一份备份还在，不因此拒绝写入。
            recovery::Postpone(problem.what());
        }
    }
    if (!changed || now.encrypted) {
        return;
    }
    const std::vector<recovery::Page> pages = ReadTextPages();
    if (look().encrypted) {
        return;  // 用户刚设了密码，下次写入以前换成加密的副本
    }
    if (recovery::Keep(pages, true)) {
        g_kept = now;
    }
}

void Workspace::BeforeCompile() {
    const std::lock_guard lock(write_mutex_);
    if (project::CrashedIn()) {
        return;
    }
    try {
        CheckSession();
        const auto [identity, mark, saving, modified] = main_thread_.Call([] {
            const bool modified = project::GetState().modified;
            return std::tuple(project::GetIdentity(), project::GetChangeMark(), project::GetSaveMark(), modified);
        });
        recovery::CheckSaved(identity.number, saving);
        // 没有没存盘的改动时，原来的工程文件就是最新的。
        if (modified && recovery::Due(identity.number, mark.encrypted, g_copied != mark, recovery::When::kBeforeCompile)) {
            try {
                std::filesystem::path path;
                CopyProject(recovery::Kind::kRecovery, path);
            } catch (const Problem& problem) {
                recovery::Postpone(problem.what());
                if (session_) {
                    UpdateRecovery({});  // 至少留下代码
                }
            }
        }
    } catch (...) {
        recovery::Missed(WhyMissed());
    }
}

std::vector<recovery::Page> Workspace::ReadTextPages() {
    const std::vector<project::Page> found = main_thread_.Call(project::ListPages);
    std::vector<recovery::Page> pages = ListRecoveryPages(found);
    for (recovery::Page& page : pages) {
        if (page.has_text) {
            page.text = ReadTextPage({static_cast<PageType>(page.key >> 32), static_cast<std::uint32_t>(page.key)});
        }
    }
    return pages;
}

std::string Workspace::ReadTextPage(project::PageId id) {
    std::string text;
    if (id.type == PageType::kConstant) {
        // 常量页里长文本只有长度，所以用和 export_project 一样带全文的写法。
        try {
            for (const char c : export_text::Constants(ReadConstants({}, true))) {
                text.append(c == '\n' ? "\r\n" : std::string_view(&c, 1));  // 和别的页一样
            }
            return text;
        } catch (const Problem& problem) {
            text = "' " + std::string(problem.what()) + "。长文本只有长度，不能照着写回。\r\n";
        }
    }
    return text + GbkToUtf8(main_thread_.Call([&] { return project::ReadPage(id); }));
}

// 把工程完整地存一份到备份文件夹，恢复文件从它重新开始。path 得到文件的路径。没有写成时抛 Problem，里面只有原因。
project::Identity Workspace::CopyProject(recovery::Kind kind, std::filesystem::path& path) {
    recovery::Draft draft(backup_folder_);
    const std::string narrow = NarrowPath(backup_folder_, draft.path().filename().wstring());
    bool written = false;
    project::ChangeMark mark{};
    std::string time;
    std::vector<project::Page> pages;
    std::chrono::steady_clock::duration cost{};
    // 没有密码时只在主线程导出到内存。有密码时不能这样，写到磁盘上的必须是 IDE 加密过的内容。
    auto [identity, saving, image] = main_thread_.Call([&] {
        std::optional<project::Image> plain;
        const auto begun = std::chrono::steady_clock::now();
        if (!project::HasPassword()) {
            plain.emplace(project::ExportImage());
        } else if (narrow.empty()) {
            throw Problem("工程有密码，备份要由 IDE 加密保存，但它打不开备份文件夹的路径（太长，或者有系统代码页以外的字符）");
        } else {
            written = project::SaveEncrypted(narrow);
        }
        cost = std::chrono::steady_clock::now() - begun;
        mark = project::GetChangeMark();
        time = recovery::TimeNow();
        pages = project::ListPages();
        return std::tuple(project::GetIdentity(), project::GetSaveMark(), std::move(plain));
    });
    if (image) {
        written = draft.Write(image->bytes(), image->tail());
    }
    if (written && !project::IsWholeFile(draft.path(), !image)) {
        if (!image) {
            throw Problem("工程有密码，但写出来的备份没有加密，不能留在磁盘上");
        }
        written = false;
    }
    const std::filesystem::path source = PathOf(saving.path);
    recovery::Backup backup;
    if (written) {
        backup = draft.Commit(kind, source.empty() ? L"未保存的工程" : source.stem().wstring());
    }
    path = backup.path;
    if (path.empty()) {
        throw Problem(draft.problem().empty() ? "IDE 没有写出完整的文件，可能是磁盘满了" : draft.problem());
    }
    if (main_thread_.Call(project::GetIdentity) != identity) {
        throw project::Error(project::Error::Reason::kBusy, "用户刚刚打开了别的工程，没有修改。请重新读取后再试");
    }
    recovery::Start({kind, std::move(backup), identity.number, !image, std::chrono::ceil<std::chrono::milliseconds>(cost), time,
                     std::move(saving)},
                    ListRecoveryPages(pages));
    g_copied = mark;
    g_kept.reset();
    if (!image) {
        g_kept = mark;
        return identity;
    }
    try {
        const std::vector<recovery::Page> texts = ReadTextPages();
        // 刚存完用户就改了的话，分不清哪些页和副本不同，下次写入以前全部留下。
        if (main_thread_.Call(project::GetChangeMark) == mark) {
            recovery::SetCopied(texts);
            g_kept = mark;
        }
    } catch (const std::exception&) {
        // 副本已经写好，读不到时和上面一样处理。
    }
    return identity;
}
