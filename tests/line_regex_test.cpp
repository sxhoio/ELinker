#include "check.h"
#include "line_regex.h"

#include <psapi.h>

#include <chrono>

namespace {

using Hits = std::map<int, std::vector<int>>;

std::vector<int> Lines(const std::string& pattern, const std::string& text, bool case_insensitive = false) {
    LineRegex regex({pattern}, case_insensitive);
    std::vector<int> lines;
    for (const auto& [line, matched] : regex.Find(text)) {
        lines.push_back(line);
    }
    return lines;
}

// 返回错误说明，并打印用时；没出错返回空串。
std::string Failure(const std::string& pattern, const std::string& text) {
    const auto begin = std::chrono::steady_clock::now();
    std::string message;
    try {
        Lines(pattern, text);
    } catch (const LineRegex::Error& error) {
        message = error.what();
    }
    const auto used = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - begin);
    std::printf("     %s -> %lld ms %s\n", pattern.substr(0, 40).c_str(), used.count(), message.c_str());
    CHECK(used.count() < 2000);
    return message;
}

SIZE_T PrivateBytes() {
    PROCESS_MEMORY_COUNTERS_EX counters{};
    GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters), sizeof counters);
    return counters.PrivateUsage;
}

bool Has(const std::string& text, const char* part) { return text.find(part) != text.npos; }

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    SetConsoleOutputCP(CP_UTF8);

    // 第一次使用的耗时和内存，要放在最前面。
    {
        CHECK(!GetModuleHandleW(L"icu.dll"));
        const SIZE_T before = PrivateBytes();
        const auto begin = std::chrono::steady_clock::now();
        CHECK(Lines("\\w+\\d", "计次1") == std::vector<int>{1});
        const auto used = std::chrono::steady_clock::now() - begin;
        std::printf("     first use: %.2f ms, private +%zu KB\n",
                    std::chrono::duration<double, std::milli>(used).count(), (PrivateBytes() - before) / 1024);
    }

    const std::string text =
        ".子程序 取数据, 整数型\n"    // 1
        "    返回 (账号Ａ１２３)\n"   // 2
        "\n"                          // 3
        "Debug.Print (\"ABC\")\n"     // 4
        "    abc ＝ 1";               // 5

    CHECK(Lines("账号", text) == std::vector<int>{2});
    CHECK(Lines("Ａ１+２", text) == std::vector<int>{2});
    CHECK(Lines("[Ａ-Ｚ][０-９]{3}", text) == std::vector<int>{2});
    CHECK(Lines("\\d{3}", text) == std::vector<int>{2});  // \d 包括全角数字
    CHECK((Lines("abc", text) == std::vector<int>{5}));
    CHECK((Lines("abc", text, true) == std::vector<int>{4, 5}));
    CHECK(Lines("ａ１", text, true) == std::vector<int>{2});  // 全角字母也不分大小写
    CHECK((Lines("^\\.子程序\\s", text) == std::vector<int>{1}));
    CHECK(Lines("整数型$", text) == std::vector<int>{1});
    CHECK(Lines("^子程序", text).empty());
    CHECK((Lines("[取返]", text) == std::vector<int>{1, 2}));
    CHECK((Lines("[^\\s\\x00-\\x7F]{2}", "ab\n中文\n  ") == std::vector<int>{2}));
    CHECK((Lines("(取|返)(数据|回)", text) == std::vector<int>{1, 2}));
    CHECK((Lines("^ {4}\\S+", text) == std::vector<int>{2, 5}));
    CHECK(Lines("(.)\\1", "abc\naab") == std::vector<int>{2});
    CHECK(Lines("(?<=返回 )\\(", text) == std::vector<int>{2});
    CHECK(Lines("^.$", "𠀀\nab") == std::vector<int>{1});  // 代理对算一个字符

    // 空匹配不算命中。
    CHECK(Lines("x*", text).empty());
    CHECK(Lines("^", text).empty());
    CHECK(Lines("^$", text).empty());
    CHECK(Lines("\\b", text).empty());
    CHECK(Lines("x*", "aaxa\nbbb") == std::vector<int>{1});
    CHECK(Lines("abc", "").empty());
    CHECK(Lines("a", "a\n") == std::vector<int>{1});

    // 多个表达式，同一行多处命中只记一次。
    {
        LineRegex regex({"b+", "a"}, false);
        CHECK((regex.Find("abab\nccc\na") == Hits{{1, {0, 1}}, {3, {1}}}));
        CHECK((regex.Find("b") == Hits{{1, {0}}}));
    }

    // 超长的行。
    {
        const std::string huge(2'000'000, 'a');
        CHECK(Lines("b$", huge + "b") == std::vector<int>{1});
        CHECK(Lines("^a+$", std::string(200'000, 'a')) == std::vector<int>{1});
        CHECK(Has(Failure("^a+$", huge), "内存上限"));
        CHECK(Has(Failure("^(a|b)*$", huge), "内存上限"));
    }

    // 非法写法：说明是第几个、哪个位置。
    for (const char* bad : {"(ab", "ab)", "[ab", "*a", "a{2,1}", "a{x}", "\\", "[z-a]", "\\2", "(?<=a+)b", "\\p{nope}"}) {
        CHECK(Has(Failure(bad, "abc"), "写法不对"));
    }
    CHECK(Has(Failure("中文内容[z-a]", "abc"), "第 8 个字符"));
    CHECK(Has(Failure(std::string(1001, 'a'), "abc"), "最长"));
    try {
        LineRegex regex({"ok", "("}, false);
        CHECK(false);
    } catch (const LineRegex::Error& error) {
        CHECK(Has(error.what(), "第 2 个"));
    }

    // 灾难性回溯和其他很慢的写法，都要在上限内返回。
    const std::string many(5000, 'a');
    CHECK(Has(Failure("(a+)+$", many + "!"), "时间上限"));
    CHECK(Has(Failure("(a|a)*b", many), "上限"));
    CHECK(Has(Failure("(a*)*(a*)*b", many), "上限"));
    CHECK(Has(Failure("a*a*a*a*b", many), "时间上限"));
    CHECK(Has(Failure(".*.*.*=.*x", std::string(20000, '=')), "时间上限"));
    CHECK(Has(Failure("a.*b", std::string(300'000, 'a')), "时间上限"));
    CHECK(Has(Failure("^(a+)\\1+b", std::string(100'000, 'a')), "上限"));
    CHECK(Has(Failure("(?:(?:(?:a?){100}){100}){100}b", many), "上限"));
    CHECK(Has(Failure("x*", std::string(3'000'000, 'a')), "") );

    // 时间上限按整次搜索算：很多页累加起来超时也要停。
    {
        LineRegex regex({"(a+)+$"}, false, std::chrono::milliseconds(200));
        const std::string page = std::string(18, 'a') + "!\n";
        const auto begin = std::chrono::steady_clock::now();
        bool stopped = false;
        for (int i = 0; i < 100'000 && !stopped; ++i) {
            try {
                regex.Find(page);
            } catch (const LineRegex::Error&) {
                stopped = true;
            }
        }
        const auto used = std::chrono::steady_clock::now() - begin;
        CHECK(stopped);
        CHECK(used < std::chrono::milliseconds(600));
    }

    // 超时不影响下一次搜索。
    CHECK(Lines("a", "a") == std::vector<int>{1});
    return Failures();
}
