// 逐行比较和 unified diff：把差异应用到旧文本上要得到新文本。
#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <malloc.h>
#include <new>
#include <random>
#include <vector>

#include "check.h"
#include "ide/code_text.h"
#include "line_diff.h"

// 记下堆上最多同时占了多少字节，用来量比较时的内存。
namespace {
std::size_t g_used = 0;
std::size_t g_peak = 0;
}  // namespace

void* operator new(std::size_t size) {
    void* const memory = std::malloc(size ? size : 1);
    if (!memory) throw std::bad_alloc();
    g_used += _msize(memory);
    g_peak = std::max(g_peak, g_used);
    return memory;
}

void operator delete(void* memory) noexcept {
    if (memory) g_used -= _msize(memory);
    std::free(memory);
}

void operator delete(void* memory, std::size_t) noexcept {
    operator delete(memory);
}

namespace {

using Strings = std::vector<std::string>;

std::string Join(const Strings& lines) {
    std::string text;
    for (const std::string& line : lines) {
        text += line + "\n";
    }
    return text;
}

Strings Split(const std::string& text) {
    const auto lines = code_text::Lines(text);
    return {lines.begin(), lines.end()};
}

// 改动本身能不能把旧文本变成新文本，带的前后文是不是和旧文本一致。
bool Applies(const std::vector<line_diff::Hunk>& hunks, const Strings& old_lines, const Strings& new_lines) {
    Strings result;
    std::size_t at = 0;
    for (const line_diff::Hunk& hunk : hunks) {
        const auto begin = static_cast<std::size_t>(hunk.old_line) - 1;
        if (begin < at || begin + hunk.removed.size() > old_lines.size()) return false;
        result.insert(result.end(), old_lines.begin() + at, old_lines.begin() + begin);
        if (result.size() + 1 != static_cast<std::size_t>(hunk.new_line)) return false;
        if (!std::equal(hunk.removed.begin(), hunk.removed.end(), old_lines.begin() + begin)) return false;
        if (hunk.before.size() > begin ||
            !std::equal(hunk.before.begin(), hunk.before.end(), old_lines.begin() + (begin - hunk.before.size()))) return false;
        at = begin + hunk.removed.size();
        if (at + hunk.after.size() > old_lines.size() ||
            !std::equal(hunk.after.begin(), hunk.after.end(), old_lines.begin() + at)) return false;
        result.insert(result.end(), hunk.added.begin(), hunk.added.end());
    }
    result.insert(result.end(), old_lines.begin() + at, old_lines.end());
    return result == new_lines;
}

struct Parsed {
    bool good = true;
    int blocks = 0;
    int notes = 0;
    Strings result;
};

// 按 @@ 行解析没有省略的 unified diff 并应用。行号和行数都要对得上。
Parsed Apply(const std::string& diff, const Strings& old_lines) {
    Parsed parsed;
    std::size_t at = 0;
    const Strings lines = Split(diff);
    for (std::size_t i = 0; i < lines.size();) {
        int old_line = 0, old_count = 0, new_line = 0, new_count = 0;
        if (sscanf_s(lines[i].c_str(), "@@ -%d,%d +%d,%d @@", &old_line, &old_count, &new_line, &new_count) != 4) {
            parsed.good = false;
            return parsed;
        }
        ++i;
        ++parsed.blocks;
        const auto begin = static_cast<std::size_t>(old_count ? old_line - 1 : old_line);
        if (begin < at || begin > old_lines.size()) {
            parsed.good = false;
            return parsed;
        }
        parsed.result.insert(parsed.result.end(), old_lines.begin() + at, old_lines.begin() + begin);
        at = begin;
        parsed.good = parsed.good && parsed.result.size() == static_cast<std::size_t>(new_count ? new_line - 1 : new_line);
        int seen_old = 0, seen_new = 0;
        for (; i < lines.size() && !lines[i].starts_with("@@ "); ++i) {
            const char mark = lines[i][0];
            const std::string content = lines[i].substr(1);
            if (mark == ' ' || mark == '-') {
                parsed.good = parsed.good && at < old_lines.size() && old_lines[at] == content;
                ++at;
                ++seen_old;
            }
            if (mark == ' ' || mark == '+') {
                parsed.result.push_back(content);
                ++seen_new;
            }
        }
        parsed.good = parsed.good && seen_old == old_count && seen_new == new_count;
    }
    parsed.result.insert(parsed.result.end(), old_lines.begin() + std::min(at, old_lines.size()), old_lines.end());
    return parsed;
}

// 改动和（没有省略时的）文字两种结果都应用回去核对。
bool Same(const Strings& old_lines, const Strings& new_lines) {
    const auto hunks = line_diff::Diff(Join(old_lines), Join(new_lines));
    if (!Applies(hunks, old_lines, new_lines)) return false;
    const std::string text = line_diff::Format(hunks);
    if (text.starts_with("（")) return true;
    const Parsed parsed = Apply(text, old_lines);
    return parsed.good && parsed.result == new_lines;
}

int Count(const std::string& text, const std::string& part) {
    int count = 0;
    for (auto at = text.find(part); at != std::string::npos; at = text.find(part, at + part.size())) ++count;
    return count;
}

// 像代码一样的页：空行和结束语句大量重复。
Strings Page(int lines) {
    Strings page{".版本 2", "", ".程序集 窗口程序集_启动窗口", ""};
    for (int sub = 1; static_cast<int>(page.size()) < lines; ++sub) {
        const std::string name = std::to_string(sub);
        const Strings body{".子程序 处理任务" + name, ".局部变量 序号, 整数型", "", "序号 ＝ " + name, ".如果真 (序号 ＞ 0)",
                           "    输出调试文本 (“任务" + name + "”)", ".如果真结束", "", "返回 ()", ""};
        page.insert(page.end(), body.begin(), body.end());
    }
    page.resize(static_cast<std::size_t>(lines));
    return page;
}

// 在 places 处各改一行，分布在整页。
Strings Changed(Strings page, int places) {
    const std::size_t step = page.size() / static_cast<std::size_t>(places);
    for (int i = 0; i < places; ++i) {
        page[static_cast<std::size_t>(i) * step + step / 2] = "' 改过的第 " + std::to_string(i + 1) + " 处";
    }
    return page;
}

double Milliseconds(const Strings& old_lines, const Strings& new_lines, std::size_t& hunks) {
    const std::string a = Join(old_lines);
    const std::string b = Join(new_lines);
    const std::size_t held = g_used;
    g_peak = held;
    const auto start = std::chrono::steady_clock::now();
    const auto found = line_diff::Diff(a, b);
    const std::string text = line_diff::Format(found);
    const std::chrono::duration<double, std::milli> used = std::chrono::steady_clock::now() - start;
    hunks = found.size();
    std::printf("     峰值内存 %zu KB\n", (g_peak - held) / 1024);
    CHECK(g_peak - held < 4 * 1024 * 1024);
    CHECK(Applies(found, old_lines, new_lines));
    return used.count();
}

}  // namespace

int main() {
    SetConsoleOutputCP(CP_UTF8);
    std::setvbuf(stdout, nullptr, _IONBF, 0);

    const Strings page = Page(3000);
    {
        const Strings changed = Changed(page, 6);
        const auto hunks = line_diff::Diff(Join(page), Join(changed));
        const std::string text = line_diff::Format(hunks);
        CHECK(hunks.size() == 6);
        CHECK(Count(text, "@@ -") == 6 && !text.starts_with("（"));
        CHECK(Same(page, changed));
        std::printf("---- 3000 行改 6 处\n%s----\n", text.c_str());
    }
    {  // 只插入、只删除、开头和结尾
        Strings inserted = page;
        inserted.insert(inserted.begin() + 1500, {"甲", "乙"});
        CHECK(line_diff::Diff(Join(page), Join(inserted)).size() == 1 && Same(page, inserted));
        CHECK(Same(inserted, page));
        const Strings ten = {"1", "2", "3", "4", "5", "6", "7", "8", "9", "10"};
        Strings ends = ten;
        ends.front() = "头";
        ends.back() = "尾";
        CHECK(line_diff::Format(line_diff::Diff(Join(ten), Join(ends))) ==
              "@@ -1,4 +1,4 @@\n-1\n+头\n 2\n 3\n 4\n@@ -7,4 +7,4 @@\n 7\n 8\n 9\n-10\n+尾\n");
        Strings grown = ten;
        grown.insert(grown.begin(), "前");
        grown.push_back("后");
        CHECK(Same(ten, grown) && Same(grown, ten));
    }
    {  // 相隔 6 行以内合并，7 行分开
        const Strings ten = {"1", "2", "3", "4", "5", "6", "7", "8", "9", "10"};
        for (int gap = 0; gap <= 7; ++gap) {
            Strings moved = ten;
            moved[0] = "甲";
            moved[static_cast<std::size_t>(gap) + 1] = "乙";
            const std::string text = line_diff::Format(line_diff::Diff(Join(ten), Join(moved)));
            CHECK(Count(text, "@@ -") == (gap <= 6 ? 1 : 2) && Same(ten, moved));
        }
    }
    {  // 空页、没有变化
        CHECK(line_diff::Diff(Join(page), Join(page)).empty() && line_diff::Format({}).empty());
        CHECK(line_diff::Format(line_diff::Diff("", "甲\n乙\n")) == "@@ -0,0 +1,2 @@\n+甲\n+乙\n");
        CHECK(line_diff::Format(line_diff::Diff("甲\n", "")) == "@@ -1,1 +0,0 @@\n-甲\n");
        CHECK(Same({}, page) && Same(page, {}));
    }
    {  // 整页重写：删除和新增的开头都看得到
        Strings rewritten;
        for (std::size_t i = 0; i < page.size(); ++i) rewritten.push_back("新的第 " + std::to_string(i) + " 行");
        const std::string text = line_diff::Format(line_diff::Diff(Join(page), Join(rewritten)));
        CHECK(Same(page, rewritten));
        CHECK(text.find("\n-.版本 2\n") != std::string::npos && text.find("\n+新的第 0 行\n") != std::string::npos);
        CHECK(text.find("行删除）") != std::string::npos && text.find("行新增）") != std::string::npos);
        CHECK(Count(text, "\n") <= 505);
    }
    {  // 一大段删除不能挤掉后面的改动
        Strings mixed = page;
        mixed[2900] = "后面改的一行";
        mixed.erase(mixed.begin() + 100, mixed.begin() + 1100);
        mixed.insert(mixed.begin() + 50, "前面加的一行");
        const std::string text = line_diff::Format(line_diff::Diff(Join(page), Join(mixed)));
        CHECK(text.find("\n+前面加的一行\n") != std::string::npos && text.find("\n+后面改的一行\n") != std::string::npos);
        CHECK(text.starts_with("（内容太长，有省略。差异一共 3 处，删除 1001 行、新增 2 行；下面列出 3 处）\n"));
        CHECK(Count(text, "\n") <= 505 && Same(page, mixed));
    }
    {  // 处数太多时写明一共几处、列出几处
        const Strings changed = Changed(page, 200);
        const std::string text = line_diff::Format(line_diff::Diff(Join(page), Join(changed)));
        CHECK(text.starts_with("（内容太长，有省略。差异一共 200 处，删除 200 行、新增 200 行；下面列出 "));
        CHECK(Count(text, "@@ -") < 200 && Count(text, "\n") <= 505);
    }
    {  // 改动很碎、合成了一段
        Strings dense = page;
        for (std::size_t i = 0; i < 2000; i += 3) dense[i] = "碎改" + std::to_string(i);
        const std::string text = line_diff::Format(line_diff::Diff(Join(page), Join(dense)));
        CHECK(text.find("\n+碎改0\n") != std::string::npos && text.find("余下的不再列出") != std::string::npos);
        CHECK(Count(text, "\n") <= 510 && Same(page, dense));
    }
    {  // 超过上限的整页重写部分不影响别处的改动
        Strings big = Page(10000);
        Strings changed = big;
        changed[50] = "开头改的一行";
        for (std::size_t i = 3000; i < 6000; ++i) changed[i] = i % 3 ? "重写" + std::to_string(i) : "";
        changed[9900] = "结尾改的一行";
        const auto hunks = line_diff::Diff(Join(big), Join(changed));
        CHECK(hunks.front().removed.size() == 1 && hunks.front().old_line == 51);
        CHECK(hunks.back().removed.size() == 1 && hunks.back().old_line == 9901);
        CHECK(Applies(hunks, big, changed));
    }
    {  // 随机改动，行的种类很少，重复很多
        std::mt19937 random(20261224);
        const auto below = [&](std::size_t n) { return static_cast<std::size_t>(random() % n); };
        bool all = true;
        for (int round = 0; round < 3000 && all; ++round) {
            const std::size_t kinds = 1 + below(round % 2 ? 4 : 60);
            const auto line = [&] { return below(5) ? std::to_string(below(kinds)) : std::string(); };
            Strings a(below(80));
            for (std::string& each : a) each = line();
            Strings b = a;
            for (std::size_t edit = below(8); edit > 0; --edit) {
                const std::size_t at = below(b.size() + 1);
                b.erase(b.begin() + at, b.begin() + std::min(b.size(), at + below(10)));
                Strings added(below(10));
                for (std::string& each : added) each = line();
                b.insert(b.begin() + std::min(at, b.size()), added.begin(), added.end());
            }
            all = Same(a, b);
        }
        CHECK(all);
        // 大页、大量改动，会走到切分和放弃细分的分支。
        for (int round = 0; round < 6; ++round) {
            const std::size_t kinds = round % 2 ? 5 : 3000;
            Strings a(4000), b(3000 + below(2000));
            for (std::string& each : a) each = std::to_string(below(kinds));
            for (std::string& each : b) each = std::to_string(below(kinds));
            if (round >= 4) std::copy(a.begin(), a.begin() + 1500, b.begin() + 700);
            CHECK(Applies(line_diff::Diff(Join(a), Join(b)), a, b));
        }
    }
    {  // 耗时
        const Strings big = Page(10000);
        Strings rewritten;
        for (std::size_t i = 0; i < big.size(); ++i) rewritten.push_back(i % 4 == 2 ? "" : "新" + std::to_string(i));
        std::size_t a = 0, b = 0, c = 0;
        const double sparse = Milliseconds(page, Changed(page, 6), a);
        const double many = Milliseconds(big, Changed(big, 100), b);
        const double all = Milliseconds(big, rewritten, c);
        std::printf("3000 行 6 处：%.2f ms（%zu 处）；10000 行 100 处：%.2f ms（%zu 处）；10000 行重写：%.2f ms（%zu 处）\n",
                    sparse, a, many, b, all, c);
        CHECK(a == 6 && b == 100);
        // 最不利的情况：没有只出现一次的行，差异又很大。
        std::mt19937 random(1);
        Strings x(10000), y(10000);
        for (std::string& each : x) each = std::to_string(random() % 5);
        for (std::string& each : y) each = std::to_string(random() % 5);
        const double repeated = Milliseconds(x, y, c);
        std::printf("10000 行全是重复行、差异很大：%.2f ms（%zu 处）\n", repeated, c);
    }
    return Failures();
}
