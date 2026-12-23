#include "ide/record_format.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "ide/code_text.h"
#include "ide/gbk.h"
#include "text.h"

namespace record_format {

using records::Type;

namespace {

constexpr char kEmptyTag = 0x16;
constexpr char kNumberTag = 0x17;
constexpr char kLogicTag = 0x18;
constexpr char kDateTag = 0x19;
constexpr char kTextTag = 0x1A;

template <class T>
T Load(std::string_view bytes, std::size_t offset) {
    T value;
    std::memcpy(&value, bytes.data() + offset, sizeof(value));
    return value;
}

template <class T>
std::string Bytes(const T& value) {
    return {reinterpret_cast<const char*>(&value), sizeof(value)};
}

bool IsText(std::string_view body) {
    return body.size() >= 6 && body[0] == kTextTag && Load<std::uint32_t>(body, 1) == body.size() - 5 && body.back() == 0;
}

std::string Trim(std::string_view text) {
    const auto first = text.find_first_not_of(' ');
    return first == text.npos ? std::string() : std::string(text.substr(first, text.find_last_not_of(' ') - first + 1));
}

// ---------------------------------------------------------------- 日期

using Days = std::chrono::sys_days;
constexpr Days kOleEpoch = std::chrono::year{1899} / 12 / 30;
constexpr int kDaySeconds = 86400;

// OLE 日期：整数部分是天数，小数部分是当天的时间。天数为负时，小数部分仍然往后算，只是写成负数。
double ToOle(Days day, int seconds) {
    const double days = (day - kOleEpoch).count();
    const double time = static_cast<double>(seconds) / kDaySeconds;
    return days < 0 ? days - time : days + time;
}

std::string DateText(double value) {
    if (!(value > -700000 && value < 3000000)) {
        return {};
    }
    double days = std::trunc(value);
    long seconds = std::lround(std::fabs(value - days) * kDaySeconds);
    if (seconds == kDaySeconds) {
        ++days;
        seconds = 0;
    }
    const std::chrono::year_month_day date{kOleEpoch + std::chrono::days(static_cast<int>(days))};
    wchar_t text[64];
    int length = swprintf_s(text, L"[%d年%u月%u日", static_cast<int>(date.year()), static_cast<unsigned>(date.month()),
                            static_cast<unsigned>(date.day()));
    if (seconds != 0) {
        length += swprintf_s(text + length, std::size(text) - static_cast<std::size_t>(length), L"%ld时%ld分%ld秒",
                             seconds / 3600, seconds / 60 % 60, seconds % 60);
    }
    text[length] = L']';
    return ToUtf8({text, static_cast<std::size_t>(length) + 1});
}

// 认得 [2026年1月2日3时4分5秒]、2026-01-02 03:04:05、2026/1/2T3:04 这些写法。
bool ParseDate(const std::string& text, double& value) {
    int numbers[6] = {0, 1, 1, 0, 0, 0};
    int count = 0;
    for (const char *at = text.data(), *const end = at + text.size(); at < end;) {
        if (*at < '0' || *at > '9') {
            ++at;
            continue;
        }
        if (count == 6) {
            return false;
        }
        const auto [next, error] = std::from_chars(at, end, numbers[count++]);
        if (error != std::errc()) {
            return false;
        }
        at = next;
    }
    // 除了数字只能有这些分隔的字。
    static constexpr std::string_view kSeparators = "[]-/:T 年月日时分秒";
    for (std::size_t i = 0; i < text.size();) {
        const std::size_t size = text[i] & 0x80 ? 3 : 1;
        if (!(text[i] >= '0' && text[i] <= '9') && kSeparators.find(std::string_view(text).substr(i, size)) == kSeparators.npos) {
            return false;
        }
        i += size;
    }
    const std::chrono::year_month_day date{std::chrono::year(numbers[0]), std::chrono::month(static_cast<unsigned>(numbers[1])),
                                           std::chrono::day(static_cast<unsigned>(numbers[2]))};
    if (count < 3 || !date.ok() || numbers[0] < 100 || numbers[0] > 9999 || numbers[3] > 23 || numbers[4] > 59 ||
        numbers[5] > 59) {
        return false;
    }
    value = ToOle(Days(date), numbers[3] * 3600 + numbers[4] * 60 + numbers[5]);
    return true;
}

// ---------------------------------------------------------------- 数值

// 能还原出同一个值的最短写法，整数不用指数。不用 std::to_chars：它带的表有 114 KB，会让插件超过体积指标。
std::string NumberText(double value) {
    char text[64];
    if (std::trunc(value) == value && std::fabs(value) < 1e18) {
        std::snprintf(text, sizeof(text), "%.0f", value);
        return text;
    }
    for (int digits = 1; digits <= 17; ++digits) {
        std::snprintf(text, sizeof(text), "%.*g", digits, value);
        if (std::strtod(text, nullptr) == value) {
            break;
        }
    }
    return text;
}

std::string ParseNumber(const std::string& text, double& value) {
    const char* const begin = text.data() + (text.starts_with('+') ? 1 : 0);
    const char* const end = text.data() + text.size();
    // 不用 from_chars：小数的那一版会让程序大十几 KB。strtod 多认开头的空白、第二个正号和十六进制，这里排除掉。
    const char* const digits_at = begin + (*begin == '-' ? 1 : 0);
    const bool plain = !std::isspace(static_cast<unsigned char>(*begin)) && *begin != '+' &&
                       !(digits_at[0] == '0' && (digits_at[1] == 'x' || digits_at[1] == 'X'));
    char* next = nullptr;
    errno = 0;
    value = plain ? std::strtod(begin, &next) : 0;
    if (errno == ERANGE && (value == 0 || std::isinf(value))) {
        return "数值“" + text + "”超出双精度小数的范围";
    }
    if (!plain || next == begin || next != end || !std::isfinite(value)) {
        return "“" + text + "”不是数值。要写成十进制，例如 123、-3.14、1.5e-7";
    }
    // 双精度小数只能精确表示 15 到 17 位，更长的整数会悄悄变成别的数。
    const std::string digits(begin + (*begin == '-' ? 1 : 0), end);
    if (digits.size() > 15 && digits.find_first_not_of("0123456789") == digits.npos) {
        char exact[400];
        std::snprintf(exact, sizeof(exact), "%.0f", std::fabs(value));
        if (digits.substr(std::min(digits.find_first_not_of('0'), digits.size() - 1)) != exact) {
            return "整数“" + text + "”太长，存成数值会变成 " + exact + "。请改用文本类型";
        }
    }
    return {};
}

}  // namespace

// ---------------------------------------------------------------- 记录

bool Split(project::PageType type, std::string_view content, Record& record) {
    const std::size_t name_end = content.find('\0', 2);
    const std::size_t comment_end = name_end == content.npos ? content.npos : content.find('\0', name_end + 1);
    if (content.size() < 2 || comment_end == content.npos) {
        return false;
    }
    record.flags = Load<std::uint16_t>(content, 0);
    record.name = content.substr(2, name_end - 2);
    record.comment = content.substr(name_end + 1, comment_end - name_end - 1);
    record.body = content.substr(comment_end + 1);
    const std::string_view body = record.body;
    if (type != project::PageType::kConstant) {
        return body.size() >= 4 && Load<std::uint32_t>(body, 0) == body.size() - 4;
    }
    if (body.empty()) {
        return false;
    }
    switch (body[0]) {
        case kEmptyTag:
            return body.size() == 1;
        case kNumberTag:
        case kDateTag:
            return body.size() == 9;
        case kLogicTag:
            return body.size() == 3;
        default:
            return IsText(body);
    }
}

std::string Join(const Record& record) {
    return Bytes(record.flags) + record.name + '\0' + record.comment + '\0' + record.body;
}

Type TypeOf(const Record& constant) {
    if (constant.flags & kInvalidValue) {
        return Type::kInvalid;
    }
    switch (constant.body[0]) {
        case kEmptyTag:
            return Type::kEmpty;
        case kNumberTag:
            return Type::kNumber;
        case kLogicTag:
            return Type::kLogic;
        case kDateTag:
            return Type::kDate;
        default:
            return constant.flags & kLongText ? Type::kLongText : Type::kText;
    }
}

std::string ValueOf(const Record& constant) {
    const std::string_view body = constant.body;
    switch (body[0]) {
        case kEmptyTag:
            return {};
        case kNumberTag:
            return NumberText(Load<double>(body, 1));
        case kLogicTag:
            return body[1] ? "真" : "假";
        case kDateTag:
            return DateText(Load<double>(body, 1));
        default:
            return std::string(body.substr(5, body.size() - 6));
    }
}

std::string SetValue(Type type, const std::string& value, Record& constant) {
    std::uint16_t flags = constant.flags & ~(kInvalidValue | kLongText);
    std::string body;
    switch (type) {
        case Type::kEmpty:
            if (!value.empty()) {
                return "类型是空，不能有值";
            }
            body = kEmptyTag;
            break;
        case Type::kNumber: {
            double number = 0;
            if (std::string problem = ParseNumber(Trim(value), number); !problem.empty()) {
                return problem;
            }
            body = kNumberTag + Bytes(number);
            break;
        }
        case Type::kLogic: {
            const std::string text = Trim(value);
            const bool is_true = text == "真" || text == "true";
            if (!is_true && text != "假" && text != "false") {
                return "逻辑常量的值只能是“真”或“假”";
            }
            body = kLogicTag + Bytes(static_cast<std::uint16_t>(is_true ? 0xFFFF : 0));
            break;
        }
        case Type::kDate: {
            double date = 0;
            if (!ParseDate(Trim(value), date)) {
                return "“" + value + "”不是日期。要写成 [2026年1月2日3时4分5秒] 或 2026-01-02 03:04:05，年份从 100 到 9999";
            }
            body = kDateTag + Bytes(date);
            break;
        }
        case Type::kText:
        case Type::kLongText:
            if (value.find('\0') != value.npos) {
                return "文本里不能有编码为 0 的字符";
            }
            body = kTextTag + Bytes(static_cast<std::uint32_t>(value.size() + 1)) + value + '\0';
            // 普通文本常量在表格的一格里编辑，放不下换行和其他控制字符。
            if (type == Type::kLongText || std::ranges::any_of(value, [](char c) { return c >= 0 && c < ' '; })) {
                flags |= kLongText;
            }
            break;
        case Type::kInvalid:
            return "不能写入无效的值，请指定类型";
    }
    constant.flags = flags;
    constant.body = std::move(body);
    return {};
}

std::map<int, std::size_t> ShowTextLengths(std::string& page, const std::vector<project::Record>& constants) {
    constexpr std::string_view kHead = ".常量 ";
    constexpr std::string_view kMark = ", \"<文本长度: ";
    const auto name_of = [&](std::string_view line) { return line.substr(0, line.find(',')).substr(kHead.size()); };

    struct Same {
        std::vector<std::size_t> records;  // 叫这个名称的记录，按表里的先后
        std::size_t lines = 0;             // 页里叫这个名称的行数
        std::size_t next = 0;
    };
    std::map<std::string, Same, std::less<>> names;
    Record record;
    for (std::size_t i = 0; i < constants.size(); ++i) {
        // 模块带来的和没有名称的，页里没有它们的行。
        if (Split(project::PageType::kConstant, constants[i].content, record) && !(record.flags & kHidden) &&
            !record.name.empty()) {
            names[GbkToUtf8(record.name)].records.push_back(i);
        }
    }
    const std::vector<std::string_view> lines = code_text::Lines(page);
    for (const std::string_view line : lines) {
        if (line.starts_with(kHead)) {
            if (const auto found = names.find(name_of(line)); found != names.end()) {
                ++found->second.lines;
            }
        }
    }
    std::map<int, std::size_t> shown;
    std::string result;
    std::size_t copied = 0;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        const std::string_view line = lines[i];
        if (!line.starts_with(kHead)) {
            continue;
        }
        const std::string_view name = name_of(line);
        const auto found = names.find(name);
        if (found == names.end() || found->second.lines != found->second.records.size()) {
            continue;
        }
        const std::size_t index = found->second.records[found->second.next++];
        Split(project::PageType::kConstant, constants[index].content, record);
        // 普通文本的值恰好是这几个字时，页里写的是“"“<文本长度: 5>”"”；无效的值靠类型区分。
        const std::string_view rest = line.substr(kHead.size() + name.size());
        if (TypeOf(record) != Type::kLongText || !rest.starts_with(kMark)) {
            continue;
        }
        const std::size_t begin = static_cast<std::size_t>(rest.data() - page.data()) + kMark.size();
        const std::size_t end = page.find_first_not_of("0123456789", begin);
        if (end == begin || end == std::string::npos || page[end] != '>') {
            continue;
        }
        // 直接在 GBK 上数，长文本很大时省掉一次转码。0x81 到 0xFE 开头的占两个字节。
        const std::string value = ValueOf(record);
        std::size_t characters = 0;
        for (std::size_t k = 0; k < value.size(); ++k, ++characters) {
            const auto byte = static_cast<unsigned char>(value[k]);
            const unsigned char next = k + 1 < value.size() ? static_cast<unsigned char>(value[k + 1]) : 0;
            if ((byte >= 0x81 && byte <= 0xFE && next >= 0x40) || (byte == '\r' && next == '\n')) {
                ++k;
            }
        }
        result.append(page, copied, begin - copied).append(std::to_string(characters));
        copied = end;
        shown.emplace(static_cast<int>(i) + 1, index);
    }
    if (copied) {
        page = result.append(page, copied);
    }
    return shown;
}

std::string_view FileOf(const Record& resource) {
    return std::string_view(resource.body).substr(4);
}

void SetFile(std::string_view file, Record& resource) {
    resource.body = Bytes(static_cast<std::uint32_t>(file.size())).append(file);
}

const char* FormatOf(std::string_view file) {
    struct Magic {
        std::string_view bytes;
        const char* format;
    };
    using namespace std::string_view_literals;
    static constexpr Magic kMagics[] = {
        {"\x89PNG\r\n\x1A\n"sv, "png"}, {"\xFF\xD8\xFF"sv, "jpeg"},      {"GIF8"sv, "gif"},
        {"BM"sv, "bmp"},                {"\0\0\1\0"sv, "ico"},           {"\0\0\2\0"sv, "cur"},
        {"MThd"sv, "midi"},             {"ID3"sv, "mp3"},                {"\xFF\xFB"sv, "mp3"},
        {"\xFF\xF3"sv, "mp3"},          {"OggS"sv, "ogg"},               {"fLaC"sv, "flac"},
        {"PK\3\4"sv, "zip"},            {"7z\xBC\xAF\x27\x1C"sv, "7z"},  {"Rar!"sv, "rar"},
        {"\x1F\x8B"sv, "gzip"},         {"MZ"sv, "exe"},                 {"%PDF"sv, "pdf"},
        {"<?xml"sv, "xml"},             {"FWS"sv, "swf"},                {"CWS"sv, "swf"},
    };
    if (file.starts_with("MITL") && file.size() > 8) {  // 和 IDE 的判断一样，见 0x440BB0
        return "image_list";
    }
    if (file.starts_with("RIFF") && file.size() >= 12) {
        const std::string_view kind = file.substr(8, 4);
        return kind == "WAVE" ? "wav" : kind == "WEBP" ? "webp" : kind == "AVI " ? "avi" : kind == "ACON" ? "ani" : "riff";
    }
    for (const Magic& magic : kMagics) {
        if (file.starts_with(magic.bytes)) {
            return magic.format;
        }
    }
    return "unknown";
}

}  // namespace record_format
