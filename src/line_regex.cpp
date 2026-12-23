#include "line_regex.h"

#include <windows.h>

// 只用它的类型和常量，函数都用 GetProcAddress 取，不链接 icu.lib。
#include <icu.h>

#include <cstdint>

namespace {

using Clock = std::chrono::steady_clock;

constexpr int kMaxPatternLength = 1000;
constexpr int kStackLimit = 4 * 1024 * 1024;  // 字节

struct Icu {
    decltype(&uregex_open) open = nullptr;
    decltype(&uregex_close) close = nullptr;
    decltype(&uregex_setText) set_text = nullptr;
    decltype(&uregex_findNext) find_next = nullptr;
    decltype(&uregex_start) start = nullptr;
    decltype(&uregex_end) end = nullptr;
    decltype(&uregex_setStackLimit) set_stack_limit = nullptr;
    decltype(&uregex_setMatchCallback) set_match_callback = nullptr;
    decltype(&uregex_setFindProgressCallback) set_find_callback = nullptr;
    bool ready = false;

    Icu() {
        // Windows 10 1903 起是 icu.dll；1703 到 1809 的正则在 icuin.dll 里，导出名一样。
        // 只从系统目录加载。
        HMODULE module = LoadLibraryExW(L"icu.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!module) {
            module = LoadLibraryExW(L"icuin.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        }
        if (!module) {
            return;
        }
        const auto load = [&](auto& target, const char* name) {
            target = reinterpret_cast<std::remove_reference_t<decltype(target)>>(
                reinterpret_cast<void*>(GetProcAddress(module, name)));
            return target != nullptr;
        };
        ready = load(open, "uregex_open") && load(close, "uregex_close") && load(set_text, "uregex_setText") &&
                load(find_next, "uregex_findNext") && load(start, "uregex_start") && load(end, "uregex_end") &&
                load(set_stack_limit, "uregex_setStackLimit") && load(set_match_callback, "uregex_setMatchCallback") &&
                load(set_find_callback, "uregex_setFindProgressCallback");
    }
};

// 第一次用到时加载，之后一直留着。
const Icu& LoadIcu() {
    static const Icu icu;
    return icu;
}

std::wstring Widen(std::string_view text) {
    if (text.empty()) {
        return {};
    }
    const int size = static_cast<int>(text.size());
    std::wstring wide(static_cast<std::size_t>(MultiByteToWideChar(CP_UTF8, 0, text.data(), size, nullptr, 0)), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), size, wide.data(), static_cast<int>(wide.size()));
    return wide;
}

const UChar* Chars(const wchar_t* text) { return reinterpret_cast<const UChar*>(text); }

const char* Reason(UErrorCode status) {
    switch (status) {
        case U_REGEX_MISMATCHED_PAREN:
            return "圆括号不配对";
        case U_REGEX_MISSING_CLOSE_BRACKET:
            return "方括号没有闭合";
        case U_REGEX_BAD_ESCAPE_SEQUENCE:
            return "不认识的转义（反斜杠后面的字符）";
        case U_REGEX_BAD_INTERVAL:
            return "花括号里的次数写法不对";
        case U_REGEX_MAX_LT_MIN:
            return "花括号里的最大次数比最小次数小";
        case U_REGEX_NUMBER_TOO_BIG:
            return "数字太大";
        case U_REGEX_INVALID_RANGE:
            return "方括号里的范围前后颠倒";
        case U_REGEX_INVALID_BACK_REF:
            return "引用了不存在的分组";
        case U_REGEX_LOOK_BEHIND_LIMIT:
            return "后行断言的长度必须有上限";
        case U_REGEX_PROPERTY_SYNTAX:
            return "\\p 后面的属性名不对";
        case U_REGEX_PATTERN_TOO_BIG:
            return "表达式太复杂";
        case U_REGEX_UNIMPLEMENTED:
            return "用了不支持的写法";
        default:
            return "语法错误（量词前面要有内容，( [ { 等符号要按原样查找时前面加反斜杠）";
    }
}

}  // namespace

struct LineRegex::State {
    const Icu& icu;
    std::vector<URegularExpression*> compiled;
    Clock::duration remaining;
    Clock::time_point deadline;
    unsigned ticks = 0;

    explicit State(const Icu& library) : icu(library) {}
    ~State() {
        for (URegularExpression* each : compiled) {
            icu.close(each);
        }
    }

    [[noreturn]] static void TimeOut() {
        throw Error("正则匹配超过了时间上限。请换更简单的写法（避免 (a+)+、(.*)* 这类嵌套的量词），"
                    "或者用 page 缩小范围，或者不用 regex 直接查文本");
    }

    // 查找每换一个起点调一次，太频繁，隔一段才看时间。
    void Tick() {
        if ((++ticks & 63) == 0 && Clock::now() > deadline) {
            TimeOut();
        }
    }

    // ICU 在回溯很多次时调它；返回 false 就中止这次匹配。不能在这里抛异常。
    static UBool U_CALLCONV OnMatch(const void* context, int32_t) {
        return Clock::now() <= static_cast<const State*>(context)->deadline;
    }

    static UBool U_CALLCONV OnFind(const void* context, int64_t) {
        State& state = *static_cast<State*>(const_cast<void*>(context));
        return (++state.ticks & 63) != 0 || Clock::now() <= state.deadline;
    }

    bool Matches(URegularExpression* expression, const wchar_t* line, int length, int& begin) {
        UErrorCode status = U_ZERO_ERROR;
        icu.set_text(expression, Chars(line), length, &status);
        while (U_SUCCESS(status) && icu.find_next(expression, &status)) {
            begin = icu.start(expression, 0, &status);
            if (icu.end(expression, 0, &status) > begin) {
                return true;
            }
            Tick();
        }
        if (status == U_REGEX_STOPPED_BY_CALLER || status == U_REGEX_TIME_OUT) {
            TimeOut();
        }
        if (status == U_REGEX_STACK_OVERFLOW || status == U_MEMORY_ALLOCATION_ERROR) {
            throw Error("正则匹配时回溯太多，超出了内存上限。请换更简单的写法");
        }
        if (U_FAILURE(status)) {
            throw Error("正则匹配出错（ICU 错误 " + std::to_string(status) + "）");
        }
        return false;
    }
};

LineRegex::LineRegex(const std::vector<std::string>& patterns, bool case_insensitive,
                     std::chrono::milliseconds time_limit) {
    const Icu& icu = LoadIcu();
    if (!icu.ready) {
        throw Error("这台电脑的 Windows 版本太旧，没有自带的 ICU，不能用正则（需要 Windows 10 1703 或更新）。"
                    "请去掉 regex，直接查文本");
    }
    state_ = std::make_unique<State>(icu);
    state_->remaining = time_limit;
    for (std::size_t i = 0; i < patterns.size(); ++i) {
        const std::wstring pattern = Widen(patterns[i]);
        const std::string which = "第 " + std::to_string(i + 1) + " 个正则表达式";
        if (pattern.empty() || pattern.size() > kMaxPatternLength) {
            throw Error(which + "不能为空，最长 " + std::to_string(kMaxPatternLength) + " 个字符");
        }
        UErrorCode status = U_ZERO_ERROR;
        UParseError where{};
        URegularExpression* const compiled =
            icu.open(Chars(pattern.data()), static_cast<int32_t>(pattern.size()),
                     case_insensitive ? UREGEX_CASE_INSENSITIVE : 0, &where, &status);
        if (U_FAILURE(status)) {
            std::string at;
            if (where.offset >= 0) {
                // ICU 按 UTF-16 单元数，换成字符数。
                int characters = 0;
                for (std::size_t k = 0; k < pattern.size() && k < static_cast<std::size_t>(where.offset); ++k) {
                    characters += IS_LOW_SURROGATE(pattern[k]) ? 0 : 1;
                }
                at = "，出错位置在第 " + std::to_string(characters > 0 ? characters : 1) + " 个字符附近";
            }
            throw Error(which + "写法不对" + at + "：" + Reason(status));
        }
        state_->compiled.push_back(compiled);
        // 下面三项对刚编译好的表达式不会失败。
        icu.set_stack_limit(compiled, kStackLimit, &status);
        icu.set_match_callback(compiled, &State::OnMatch, state_.get(), &status);
        icu.set_find_callback(compiled, &State::OnFind, state_.get(), &status);
        if (U_FAILURE(status)) {
            throw Error("设置正则匹配的上限失败（ICU 错误 " + std::to_string(status) + "）");
        }
    }
}

LineRegex::~LineRegex() = default;

std::map<int, std::vector<int>> LineRegex::Find(std::string_view text, std::map<int, int>* columns) {
    const Clock::time_point begin = Clock::now();
    if (state_->remaining <= Clock::duration::zero()) {
        State::TimeOut();
    }
    state_->deadline = begin + state_->remaining;
    const std::wstring wide = Widen(text);
    std::map<int, std::vector<int>> hits;
    int line = 0;
    for (std::size_t first = 0; first < wide.size();) {
        std::size_t last = wide.find(L'\n', first);
        if (last == std::wstring::npos) {
            last = wide.size();
        }
        ++line;
        const int length = static_cast<int>(last - first);
        // 空行上只可能匹配到空文本。
        if (length > 0) {
            for (std::size_t i = 0; i < state_->compiled.size(); ++i) {
                state_->Tick();
                int at = 0;
                if (state_->Matches(state_->compiled[i], wide.data() + first, length, at)) {
                    hits[line].push_back(static_cast<int>(i));
                    if (columns) {
                        // GBK 里的字在 UTF-16 里都是一个单元。
                        const auto [found, added] = columns->try_emplace(line, at);
                        found->second = added || at < found->second ? at : found->second;
                    }
                }
            }
        }
        first = last + 1;
    }
    state_->remaining -= Clock::now() - begin;
    return hits;
}
