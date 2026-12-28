#include "check.h"
#include "line_regex.h"

#include <detours.h>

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

// 本线程用掉的 CPU 时间。查耗时用它：电脑很忙时墙上时间会变长，它不会跟着变。
std::chrono::milliseconds CpuTime() {
    FILETIME created, exited, kernel, user;
    GetThreadTimes(GetCurrentThread(), &created, &exited, &kernel, &user);
    const auto ticks = [](FILETIME time) {
        return (static_cast<unsigned long long>(time.dwHighDateTime) << 32) | time.dwLowDateTime;
    };
    return std::chrono::milliseconds((ticks(kernel) + ticks(user)) / 10000);
}

// 不是在测时间上限的用例用它：产品的上限按墙上时间算，电脑很忙时会提前到。
constexpr std::chrono::milliseconds kAmple{60'000};

// 返回错误说明，并打印用掉的 CPU 时间；没出错返回空串。
std::string Failure(const std::string& pattern, const std::string& text,
                    std::chrono::milliseconds limit = LineRegex::kTimeLimit, int max_cpu_ms = 2000) {
    const auto begin = CpuTime();
    std::string message;
    try {
        LineRegex({pattern}, false, limit).Find(text);
    } catch (const LineRegex::Error& error) {
        message = error.what();
    }
    const auto used = CpuTime() - begin;
    std::printf("     %s -> %lld ms %s\n", pattern.substr(0, 40).c_str(), used.count(), message.c_str());
    CHECK(used.count() < max_cpu_ms);
    return message;
}

// 很长的行要能匹配成功，而且用的 CPU 时间在产品的时间上限以内。
bool MatchesFirstLine(const std::string& pattern, const std::string& text) {
    const auto begin = CpuTime();
    const bool found = LineRegex({pattern}, false, kAmple).Find(text).contains(1);
    const auto used = CpuTime() - begin;
    std::printf("     %s -> %lld ms\n", pattern.c_str(), used.count());
    return found && used < LineRegex::kTimeLimit;
}

SIZE_T PrivateBytes() {
    PROCESS_MEMORY_COUNTERS_EX counters{};
    GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters), sizeof counters);
    return counters.PrivateUsage;
}

bool Has(const std::string& text, const char* part) { return text.find(part) != text.npos; }

}  // namespace

// 装成没有 ICU 的旧系统：Windows 7 不装补丁时，不认识“只从系统目录加载”这个标志，会直接报参数错误。
auto g_load_library = LoadLibraryExW;
HMODULE WINAPI OldLoadLibrary(LPCWSTR name, HANDLE file, DWORD flags) {
    if (flags & LOAD_LIBRARY_SEARCH_SYSTEM32) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return nullptr;
    }
    return g_load_library(name, file, flags);
}

int TestWithoutIcu() {
    DetourTransactionBegin();
    DetourAttach(&g_load_library, OldLoadLibrary);
    CHECK(DetourTransactionCommit() == NO_ERROR);
    const std::string message = Failure("a", "a");
    CHECK(Has(message, "Windows 10") && Has(message, "去掉 regex"));
    CHECK(Failure("(", "a") == message);  // 每次都要说清楚，不只是第一次
    return Failures();
}

int main(int argc, char** argv) {
    if (argc > 1 && std::string_view(argv[1]) == "--no-icu") {
        return TestWithoutIcu();  // ICU 加载后会一直留着，所以要单独一个进程
    }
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
        // 命中处按字数，不按字节；几个表达式取最靠前的。
        std::map<int, int> columns;
        regex.Find("汉字汉a\nxx ab a", &columns);
        CHECK((columns == std::map<int, int>{{1, 3}, {2, 3}}));
    }

    // 超长的行。
    {
        const std::string huge(2'000'000, 'a');
        CHECK(MatchesFirstLine("b$", huge + "b"));
        CHECK(MatchesFirstLine("^a+$", std::string(200'000, 'a')));
        CHECK(Has(Failure("^a+$", huge, kAmple), "内存上限"));
        CHECK(Has(Failure("^(a|b)*$", huge, kAmple), "内存上限"));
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
    // 反向引用每一步要比较很长一段，ICU 隔很多步才回调一次，所以超过时间上限后还要多跑一阵；较慢的机器上更明显。
    CHECK(Has(Failure("^(a+)\\1+b", std::string(100'000, 'a'), LineRegex::kTimeLimit, 10000), "上限"));
    CHECK(Has(Failure("(?:(?:(?:a?){100}){100}){100}b", many), "上限"));
    CHECK(Has(Failure("x*", std::string(3'000'000, 'a')), "") );

    // 时间上限按整次搜索算：很多页累加起来超时也要停。
    {
        LineRegex regex({"(a+)+$"}, false, std::chrono::milliseconds(200));
        const std::string page = std::string(18, 'a') + "!\n";
        const auto begin = CpuTime();
        bool stopped = false;
        for (int i = 0; i < 100'000 && !stopped; ++i) {
            try {
                regex.Find(page);
            } catch (const LineRegex::Error&) {
                stopped = true;
            }
        }
        const auto used = CpuTime() - begin;
        CHECK(stopped);
        CHECK(used < std::chrono::milliseconds(600));
    }

    // 超时不影响下一次搜索。
    CHECK(Lines("a", "a") == std::vector<int>{1});
    return Failures();
}
