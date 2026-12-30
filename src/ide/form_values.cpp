#include "ide/form_values.h"

#include <windows.h>
#include <commctrl.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <clocale>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <list>
#include <optional>
#include <string_view>
#include <utility>

#include "ide/form_access.h"
#include "ide/form_format.h"
#include "ide/form_units.h"
#include "ide/gbk.h"

namespace project {

using namespace access;
using Reason = Error::Reason;

namespace {

// ---------------------------------------------------------------- 组件类型

constexpr std::uintptr_t kCommonEvents = 0x66DDA8;  // EVENT_INFO 数组
constexpr std::uintptr_t kCommonEventCount = 0x66DE98;
// 菜单编辑器取快捷键列表的函数，来自核心支持库。返回以空指针结尾的字符串数组。
constexpr std::uintptr_t kListHotKeys = 0x675FE0;

// 事件参数和返回值用到的数据类型。其余的只写出编号。
std::string TypeName(std::uint32_t type) {
    switch (type) {
        case SDT_BYTE: return "字节型";
        case SDT_SHORT: return "短整数型";
        case SDT_INT: return "整数型";
        case SDT_INT64: return "长整数型";
        case SDT_FLOAT: return "小数型";
        case SDT_DOUBLE: return "双精度小数型";
        case SDT_BOOL: return "逻辑型";
        case SDT_DATE_TIME: return "日期时间型";
        case SDT_TEXT: return "文本型";
        case SDT_BIN: return "字节集";
        default: return "对象";
    }
}

std::string ToGbkText(const std::string& utf8) {
    std::string bad;
    return Utf8ToGbk(utf8, bad).value_or(std::string());
}

// events 指向第一个事件，两种结构大小不同，开头几项的位置相同。
ComponentClass::Event DescribeEvent(const void* events, int index) {
    const bool version2 = static_cast<const EVENT_INFO*>(events)->m_dwState & static_cast<DWORD>(EV_IS_VER2);
    const auto stride = version2 ? sizeof(EVENT_INFO2) : sizeof(EVENT_INFO);
    const auto* const event =
        reinterpret_cast<const EVENT_INFO*>(static_cast<const char*>(events) + stride * static_cast<std::size_t>(index));
    ComponentClass::Event result{LibraryText(event->m_szName), {}, {}, (event->m_dwState & EV_IS_HIDED) != 0};
    std::uint32_t returned = 0;
    if (version2) {
        returned = reinterpret_cast<const EVENT_INFO2*>(event)->m_dtRetDataType;
    } else {
        returned = event->m_dwState & EV_RETURN_INT ? SDT_INT : event->m_dwState & EV_RETURN_BOOL ? SDT_BOOL : 0;
    }
    if (returned) {
        result.result = ToGbkText(TypeName(returned));
    }
    const auto count = std::clamp(event->m_nArgCount, 0, 32);
    for (int i = 0; i < count; ++i) {
        std::string name;
        std::string type;
        if (version2) {
            const EVENT_ARG_INFO2& argument = reinterpret_cast<const EVENT_INFO2*>(event)->m_pEventArgInfo[i];
            name = LibraryText(argument.m_szName);
            type = TypeName(argument.m_dtDataType) + (argument.m_dwState & EAS_BY_REF ? "，参考" : "");
        } else {
            const EVENT_ARG_INFO& argument = event->m_pEventArgInfo[i];
            name = LibraryText(argument.m_szName);
            type = argument.m_dwState & EAS_IS_BOOL_ARG ? "逻辑型" : "整数型";
        }
        result.parameters += (i ? ", " : "") + name + ": " + ToGbkText(type);
    }
    return result;
}

// 能放到窗口上的组件，还有菜单。
bool IsUsable(std::uint32_t id, DWORD state) {
    return id == form_format::kMenuType || ((state & LDT_WIN_UNIT) && !(state & (LDT_IS_HIDED | LDT_IS_ERROR)));
}

void AddOwnEvents(const LIB_DATA_TYPE_INFO& type, std::vector<ComponentClass::Event>& events) {
    for (int event = 0; type.m_pEventBegin && event < std::min(type.m_nEventCount, 500); ++event) {
        events.push_back(DescribeEvent(type.m_pEventBegin, event));
    }
}

void AddCommonEvents(std::vector<ComponentClass::Event>& events) {
    for (int i = 0; i < At<int>(kCommonEventCount); ++i) {
        events.push_back(DescribeEvent(reinterpret_cast<const void*>(ide_version::Moved(kCommonEvents)), i));
    }
}

void AddHotKeys(std::vector<std::string>& keys) {
    if (const auto list = At<const char* const*(__cdecl*)()>(kListHotKeys)) {
        for (const char* const* name = list(); *name && keys.size() < 1000; ++name) {
            keys.push_back(LibraryText(*name));
        }
    }
}

// ---------------------------------------------------------------- 在看不见的窗口里改属性

const LIB_DATA_TYPE_INFO& RequireType(const UnitData& unit) {
    const LIB_DATA_TYPE_INFO* const type = FindComponentType(unit.type);
    if (!type) {
        throw Error(Reason::kUnsupported, "它所在的支持库没有载入，不能修改它自己的属性");
    }
    return *type;
}

[[noreturn]] void FailLibrary() {
    throw Error(Reason::kUnsupported, "它所在的支持库处理时出错，没有修改");
}

// 执行会进入支持库的工作。临时窗口的销毁也会进入支持库，所以也要保护。
using Hosts = std::list<units::Host>;
template <class Work>
void WithHosts(Work work) {
    Hosts hosts;
    const DWORD code = guard::Run([&] { work(hosts); });
    const DWORD closed = guard::Run([&] {
        while (!hosts.empty()) {
            hosts.pop_back();
        }
    });
    if (closed != 0 || code != 0) {
        FailLibrary();
    }
}
template <class Work>
void WithHost(Work work) {
    WithHosts([&](Hosts& hosts) { work(hosts.emplace_back()); });
}

HUNIT CreateUnit(units::Host& host, const UnitData& unit, std::string_view data, std::uint32_t id) {
    const LIB_DATA_TYPE_INFO* const type = FindComponentType(unit.type);
    return type ? host.Create(*type, data, unit.form, unit.width, unit.height, id) : 0;
}

// 连同它的选择夹和里面的组件一起创建，步骤和 IDE 打开设计器时（0x515E50）一样：先都建在窗口上，再移进容器，最后各发两个消息。
// 选择夹把里面的组件的编号记进自己的数据，所以这时要用真的编号。别的支持库的组件它不记，不能用，原因见 Host::Create。
HUNIT CreateInPlace(units::Host& host, const UnitData& unit, std::string_view data) {
    std::vector<HUNIT> made;
    for (const UnitData& container : unit.container) {
        made.push_back(CreateUnit(host, container, container.data, container.id));
    }
    const HUNIT created = made.emplace_back(CreateUnit(host, unit, data, unit.id));
    if (std::ranges::find(made, 0) != made.end()) {
        return 0;
    }
    if (made.size() > 1) {
        units::Host::Nest(created, made.front());
    }
    for (const UnitData& each : unit.inside) {
        if (!FindComponentType(each.type)) {  // 所在的支持库没有载入，设计器里也不会有它
            continue;
        }
        const HUNIT child = CreateUnit(host, each, each.data, HIWORD(each.type) == HIWORD(unit.type) ? each.id : 0);
        if (!child) {
            return 0;
        }
        units::Host::Nest(child, created);
        made.push_back(child);
    }
    std::ranges::for_each(made, units::Host::Settle);
    return created;
}

constexpr std::size_t kFaceName = offsetof(LOGFONTA, lfFaceName);

bool IsBlob(short type) {
    return type == UD_PIC || type == UD_ICON || type == UD_CURSOR || type == UD_MUSIC || type == UD_IMAGE_LIST ||
           type == UD_FONT || type == UD_CUSTOMIZE;
}

// ---------------------------------------------------------------- 解析属性值

std::string_view Trim(std::string_view text) {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) {
        text.remove_prefix(1);
    }
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t')) {
        text.remove_suffix(1);
    }
    return text;
}

std::optional<double> Number(const forms::Value& value) {
    if (const auto* number = std::get_if<double>(&value)) {
        return std::isfinite(*number) ? std::optional(*number) : std::nullopt;
    }
    if (const auto* text = std::get_if<std::string>(&value)) {
        return ParseNumber(std::string(Trim(*text)));
    }
    return std::nullopt;
}

std::optional<int> Integer(const forms::Value& value) {
    const std::optional<double> number = Number(value);
    if (!number || *number != std::floor(*number) || *number < std::numeric_limits<int>::min() ||
        *number > std::numeric_limits<int>::max()) {
        return std::nullopt;
    }
    return static_cast<int>(*number);
}

std::string ChoiceList(const std::vector<std::string>& choices, std::size_t first, std::size_t step) {
    std::string text;
    for (std::size_t i = first; i < choices.size(); i += step) {
        text += (text.empty() ? "“" : "、“") + GbkToUtf8(choices[i]) + "”";
    }
    return text;
}

std::string ParseColor(short type, const std::string& text, int& result) {
    if (text == "默认" || text == "透明") {
        const bool allowed = type == UD_COLOR_BACK ? text == "默认" : type == UD_COLOR_TRANS && text == "透明";
        result = static_cast<int>(CLR_DEFAULT);
        return allowed ? std::string() : "这个颜色不能是“" + text + "”，要写成 #RRGGBB";
    }
    char* end = nullptr;
    const unsigned long value = text.size() == 7 && text[0] == '#' && std::isxdigit(static_cast<unsigned char>(text[1]))
                                    ? std::strtoul(text.c_str() + 1, &end, 16) : 0;
    if (!end || *end != '\0') {
        return "要写成 #RRGGBB，例如 #FF0000 是红色";
    }
    result = static_cast<int>(RGB(value >> 16, value >> 8 & 0xFF, value & 0xFF));
    return {};
}

std::string ParseFont(const std::string& text, std::string& result) {
    if (text == "默认" || text.empty()) {
        result.clear();
        return {};
    }
    LOGFONTA font{};
    font.lfWeight = FW_NORMAL;
    int part = 0;
    std::string_view rest = text;
    for (bool more = true; more; ++part) {
        const std::size_t comma = rest.find(',');
        more = comma != std::string_view::npos;
        const std::string item(Trim(rest.substr(0, comma)));
        rest = more ? rest.substr(comma + 1) : std::string_view();
        if (part == 0) {
            const std::string name = ToGbkText(item);
            if (name.empty() || name.size() >= LF_FACESIZE) {
                return "字体名称不对，要写成例如“宋体, 9, 粗体”";
            }
            std::memcpy(font.lfFaceName, name.data(), name.size());
            const bool chinese = std::ranges::any_of(name, [](char c) { return (c & 0x80) != 0; });
            font.lfCharSet = chinese ? GB2312_CHARSET : DEFAULT_CHARSET;
        } else if (part == 1) {
            const std::optional<double> size = Number(item);
            if (!size || *size < 1 || *size > 500) {
                return "字号要在 1 到 500 之间，单位是磅，例如“宋体, 9”";
            }
            font.lfHeight = -std::lround(*size * 96.0 / 72.0);
        } else if (item == "粗体") {
            font.lfWeight = FW_BOLD;
        } else if (item == "斜体") {
            font.lfItalic = TRUE;
        } else if (item == "下划线") {
            font.lfUnderline = TRUE;
        } else if (item == "删除线") {
            font.lfStrikeOut = TRUE;
        } else {
            return "不认识字体的“" + item + "”，字号后面只能写 粗体、斜体、下划线、删除线";
        }
    }
    if (part < 2) {
        return "字体要写明字号，例如“宋体, 9”";
    }
    result.assign(reinterpret_cast<const char*>(&font), sizeof(font));
    return {};
}

// 从 1899-12-30 数起的天数。
std::optional<double> ParseDate(const std::string& text) {
    int year = 0, month = 0, day = 0, hour = 0, minute = 0, second = 0, used = 0;
    const int count = sscanf_s(text.c_str(), "%4d-%2d-%2d%n %2d:%2d:%2d%n", &year, &month, &day, &used, &hour, &minute,
                                  &second, &used);
    const std::chrono::year_month_day date{std::chrono::year(year), std::chrono::month(static_cast<unsigned>(month)),
                                           std::chrono::day(static_cast<unsigned>(day))};
    if ((count != 3 && count != 6) || static_cast<std::size_t>(used) != text.size() || !date.ok() || year < 100 || hour < 0 ||
        hour > 23 || minute < 0 || minute > 59 || second < 0 || second > 59) {
        return std::nullopt;
    }
    constexpr std::chrono::sys_days kZero = std::chrono::year(1899) / 12 / 30;
    const double days = static_cast<double>((std::chrono::sys_days(date) - kZero).count());
    const double time = (hour * 3600 + minute * 60 + second) / 86400.0;
    return days < 0 ? days - time : days + time;
}

std::string ParseText(const std::string& text, std::string& result) {
    std::string bad;
    std::string lines;
    for (std::size_t i = 0; i < text.size(); ++i) {  // 易语言的换行是 \r\n
        lines += text[i] == '\n' && (i == 0 || text[i - 1] != '\r') ? "\r\n" : std::string(1, text[i]);
    }
    const std::optional<std::string> gbk = Utf8ToGbk(lines, bad);
    if (!gbk) {
        return "里面的“" + bad + "”不在 GBK 字符集里，易语言不能保存它";
    }
    if (gbk->find('\0') != std::string::npos) {
        return "不能含有编码为 0 的字符";
    }
    result = *gbk;
    return {};
}

}  // namespace

ComponentClasses ListComponentClasses() {
    CheckAccess();
    ComponentClasses result;
    Protect("列出组件类型", [&] {
        const Libraries libraries;
        for (int i = 0; i < libraries.count; ++i) {
            const LIB_INFO* const library = libraries.list[i];
            for (int k = 0; library && library->m_pDataType && k < library->m_nDataTypeCount; ++k) {
                const LIB_DATA_TYPE_INFO& type = library->m_pDataType[k];
                const DWORD state = type.m_dwState;
                const auto id = static_cast<std::uint32_t>(MAKELONG(k + 1, i + 1));
                if (!IsUsable(id, state)) {
                    continue;
                }
                ComponentClass each{id,
                                    LibraryText(type.m_szName),
                                    LibraryText(library->m_szName),
                                    (state & LDT_IS_CONTAINER) != 0,
                                    (state & LDT_IS_TAB_UNIT) != 0,
                                    (state & LDT_IS_FUNCTION_PROVIDER) != 0,
                                    HasTabStop(state),
                                    units::CoversWindow(id),
                                    units::Describe(type),
                                    {}};
                AddOwnEvents(type, each.events);
                result.classes.push_back(std::move(each));
            }
        }
        AddCommonEvents(result.common_events);
        AddHotKeys(result.hot_keys);
    });
    return result;
}

std::vector<ComponentClass::Event> ListEvents(std::uint32_t type) {
    CheckAccess();
    std::vector<ComponentClass::Event> events;
    Protect("列出事件", [&] {
        if (const LIB_DATA_TYPE_INFO* const info = FindComponentType(type); info && IsUsable(type, info->m_dwState)) {
            AddOwnEvents(*info, events);
            if (!(info->m_dwState & LDT_IS_FUNCTION_PROVIDER) && type != form_format::kMenuType) {
                AddCommonEvents(events);
            }
        }
    });
    return events;
}

std::vector<std::string> ListHotKeys() {
    CheckAccess();
    std::vector<std::string> keys;
    Protect("列出快捷键", [&] { AddHotKeys(keys); });
    return keys;
}

namespace {

std::vector<PropertyValue> ReadData(const UnitData& unit) {
    const LIB_DATA_TYPE_INFO& type = RequireType(unit);
    std::vector<PropertyValue> values;
    WithHost([&](units::Host& host) {
        if (const HUNIT created = host.Create(type, unit.data, unit.form, unit.width, unit.height)) {
            values = units::ReadValues(type, units::Describe(type), created);
        }
    });
    if (values.empty()) {
        FailLibrary();
    }
    return values;
}

}  // namespace

std::vector<PropertyValue> ReadProperties(const UnitData& unit) {
    CheckAccess();
    return ReadData(unit);
}

int CountTabs(const UnitData& unit) {
    CheckAccess();
    const LIB_DATA_TYPE_INFO& type = RequireType(unit);
    int count = -1;
    WithHost([&](units::Host& host) {
        if (const HUNIT created = host.Create(type, unit.data, unit.form, unit.width, unit.height)) {
            constexpr std::size_t kWindowHandle = 0x1C;  // IDE 也是这样取得选择夹的当前子夹
            count = static_cast<int>(SendMessageA(Field<HWND>(reinterpret_cast<const void*>(created), kWindowHandle),
                                                  TCM_GETITEMCOUNT, 0, 0));
        }
    });
    if (count < 0) {
        FailLibrary();
    }
    return count;
}

namespace {

// 现在的值是不是已经是要的。字体还有字符集这些写不出来的内容，写法一样就行，不然原样写回也会改掉它们。
bool Matches(const PropertyInfo& info, const PropertyValue& now, const PropertyValue& wanted) {
    return SameValue(info.type, now, wanted) ||
           (info.type == UD_FONT && FormatProperty(info, now) == FormatProperty(info, wanted));
}

// 换成支持库要的格式。得到的指针指向 value 里，用完以前不能动它。
UNIT_PROPERTY_VALUE ToRaw(short kind, PropertyValue& value) {
    UNIT_PROPERTY_VALUE raw;
    if (units::IsText(kind)) {
        raw.m_szText = value.bytes.data();
    } else if (IsBlob(kind)) {
        raw.m_data.m_pData = value.bytes.empty() ? nullptr : reinterpret_cast<LPBYTE>(value.bytes.data());
        raw.m_data.m_nDataSize = static_cast<INT>(value.bytes.size());
    } else if (kind == UD_DOUBLE || kind == UD_DATE_TIME) {
        raw.m_double = value.real;
    } else {
        raw.m_int = value.number;
    }
    return raw;
}

}  // namespace

bool ChangeLiveUnit(const UnitData& unit, const std::string& data, std::uint32_t live) {
    std::vector<PropertyValue> old;
    std::vector<PropertyValue> wanted;
    try {
        old = ReadData(unit);  // 用户撤销时也会用到，那时 CheckAccess 会说 IDE 正忙
        UnitData changed = unit;
        changed.data = data;
        wanted = ReadData(changed);
    } catch (const Error&) {
        return false;
    }
    bool same = false;
    const DWORD code = guard::Run([&] {
        const LIB_DATA_TYPE_INFO& type = *FindComponentType(unit.type);
        const auto notify = units::Interface<PFN_NOTIFY_PROPERTY_CHANGED>(type, ITF_NOTIFY_PROPERTY_CHANGED);
        const std::vector<PropertyInfo> properties = units::Describe(type);
        const auto matches = [&](std::size_t i, const PropertyValue& a, const PropertyValue& b) {
            return a.known == b.known && SameValue(properties[i].type, a, b);
        };
        // 有的属性活动组件给出的本来就和数据里的不同，例如扩展界面选择夹的子夹。不碰它们。
        const std::vector<PropertyValue> before = units::ReadValues(type, properties, live);
        for (int round = 0; notify && !same && round < 3; ++round) {  // 改一项可能连带改掉前面的，再来一遍
            same = true;
            for (std::size_t i = 0; i < properties.size(); ++i) {
                // 每一项都重新读：前面的改动可能已经连带改好了它。
                if (!wanted[i].known || (matches(i, old[i], wanted[i]) && !matches(i, before[i], old[i])) ||
                    matches(i, units::ReadValues(type, {properties[i]}, live).front(), wanted[i])) {
                    continue;
                }
                same = false;
                PropertyValue value = wanted[i];
                UNIT_PROPERTY_VALUE raw = ToRaw(properties[i].type, value);
                LPTSTR tip = nullptr;
                // 返回真表示要重新创建，外形才会变。窗口自己不会重新创建，用户在属性表里改它时，IDE 也不管这个返回值。
                if (notify(live, properties[i].index, &raw, &tip) && unit.type != form_format::kWindowType) {
                    return;
                }
            }
        }
    });
    return code == 0 && same;
}

ChangedData ChangeProperties(const UnitData& unit, const std::vector<PropertyEdit>& edits) {
    CheckAccess();
    const LIB_DATA_TYPE_INFO& type = RequireType(unit);
    const bool related = !unit.container.empty() || !unit.inside.empty();
    if (related && !units::RecognizeHosted()) {
        throw Error(Reason::kUnsupported, "内部入口 0x475C60 和预期不同，可能被其他插件改过，改了会弄丢它的子夹归属，没有修改");
    }
    ChangedData result;
    bool done = false;
    WithHosts([&](Hosts& hosts) {
        units::Host& host = hosts.emplace_back();
        const std::vector<PropertyInfo> properties = units::Describe(type);
        const auto notify = units::Interface<PFN_NOTIFY_PROPERTY_CHANGED>(type, ITF_NOTIFY_PROPERTY_CHANGED);
        const auto get_all = units::Interface<PFN_GET_ALL_PROPERTY_DATA>(type, ITF_GET_ALL_PROPERTY_DATA);
        const auto create = [&](std::string_view data) {
            return host.Create(type, data, unit.form, unit.width, unit.height);
        };
        // 要改的那个。读属性做比较的总是单独创建的：子夹归属里有活动组件的指针，每次都不同。
        const auto place = [&](std::string_view data) {
            return related ? CreateInPlace(hosts.emplace_back(), unit, data) : create(data);
        };
        const auto save = [&](HUNIT created) {
            const HGLOBAL all = get_all(created);
            if (all) {
                result.data.assign(static_cast<const char*>(GlobalLock(all)), GlobalSize(all));
                GlobalUnlock(all);
                GlobalFree(all);
            }
            return all != nullptr;
        };
        HUNIT created = notify && get_all ? create(unit.data) : 0;
        if (!created) {
            return;
        }
        const std::vector<PropertyValue> before = units::ReadValues(type, properties, created);
        if (related && !(created = place(unit.data))) {
            return;
        }
        bool changed = false;
        for (const PropertyEdit& edit : edits) {
            const PropertyInfo& property = properties[static_cast<std::size_t>(edit.index)];
            // 值没变就不写：有的属性写一遍原来的值也会连带改掉别的，例如标签的“数据源”会清掉标题。
            if (const PropertyValue now = units::ReadValues(type, {property}, created).front();
                now.known && Matches(property, now, edit.value)) {
                continue;
            }
            changed = true;
            PropertyValue value = edit.value;  // 支持库的参数没写 const
            UNIT_PROPERTY_VALUE raw = ToRaw(property.type, value);
            LPTSTR tip = nullptr;
            // 返回真表示要按新的数据重新创建，外形才会变。
            if (notify(created, edit.index, &raw, &tip) && (!save(created) || !(created = place(result.data)))) {
                return;
            }
        }
        if (!changed) {
            result.data = unit.data;
            done = true;
            return;
        }
        // 按新的数据重新创建一次再读，确认存进去的就是要的。
        if (!save(created) || !(created = create(result.data))) {
            return;
        }
        const std::vector<PropertyValue> after = units::ReadValues(type, properties, created);
        for (std::size_t i = 0; i < properties.size(); ++i) {
            const auto edit = std::ranges::find(edits.rbegin(), edits.rend(), static_cast<int>(i), &PropertyEdit::index);
            if (edit == edits.rend()) {
                if (!SameValue(properties[i].type, before[i], after[i])) {
                    result.linked.push_back(static_cast<int>(i));
                }
            } else if (!after[i].known || !Matches(properties[i], after[i], edit->value)) {
                result.failed = static_cast<int>(edits.rend() - edit) - 1;
                result.actual = after[i];
            }
        }
        done = true;
    });
    if (!done && related) {
        throw Error(Reason::kUnsupported, "支持库没能把它和选择夹里的组件一起创建出来，改了会弄丢子夹归属，没有修改。请让用户在 IDE 里改");
    }
    if (!done) {
        FailLibrary();
    }
    return result;
}

bool SameValue(short type, const PropertyValue& a, const PropertyValue& b) {
    if (type == UD_BOOL) {
        return (a.number != 0) == (b.number != 0);
    }
    if (type == UD_FONT && a.bytes.size() == sizeof(LOGFONTA) && b.bytes.size() == sizeof(LOGFONTA)) {
        return a.bytes.compare(0, kFaceName, b.bytes, 0, kFaceName) == 0 &&
               std::strncmp(a.bytes.data() + kFaceName, b.bytes.data() + kFaceName, LF_FACESIZE) == 0;
    }
    return a.number == b.number && a.real == b.real && a.bytes == b.bytes;
}

std::optional<double> ParseNumber(const std::string& text) {
    // 不用 from_chars：小数的那一版会让程序大十几 KB。strtod 多认的写法（空白、十六进制、无穷大）这里排除掉。
    // 指定区域设置：运行库是整个进程共用的，别的支持库可能改过小数点。
    static const _locale_t locale = _create_locale(LC_NUMERIC, "C");
    if (text.empty() || text.find_first_not_of("0123456789+-.eE") != std::string::npos) {
        return std::nullopt;
    }
    char* end = nullptr;
    const double number = _strtod_l(text.c_str(), &end, locale);
    return *end == '\0' && std::isfinite(number) ? std::optional(number) : std::nullopt;
}

std::string BuildTextList(const std::vector<std::string>& gbk) {
    std::string bytes;
    const auto append = [&](std::uint32_t value, std::size_t size) {
        bytes.append(reinterpret_cast<const char*>(&value), size);
    };
    const auto count = static_cast<std::uint32_t>(gbk.size());
    append(std::min(count, 0xFFFFu), 2);
    if (count >= 0xFFFF) {
        append(count, 4);
    }
    for (const std::string& item : gbk) {
        append(static_cast<std::uint32_t>(item.size()), 4);
        bytes += item;
    }
    return bytes;
}

std::string ParseValue(const PropertyInfo& info, const forms::Value& value, PropertyValue& result, bool& is_file) {
    result = {};
    result.known = true;
    is_file = false;
    const std::string* const text = std::get_if<std::string>(&value);
    if (units::IsText(info.type)) {
        if (!text) {
            return "要给文本";
        }
        if (info.type == UD_PICK_TEXT &&
            std::ranges::none_of(info.choices, [&](const std::string& choice) { return GbkToUtf8(choice) == *text; })) {
            return "只能是" + ChoiceList(info.choices, 0, 1) + "之一";
        }
        return ParseText(*text, result.bytes);
    }
    switch (info.type) {
        case UD_BOOL:
            if (const bool* const flag = std::get_if<bool>(&value)) {
                result.number = *flag;
                return {};
            }
            if (text && (*text == "真" || *text == "假")) {
                result.number = *text == "真";
                return {};
            }
            return "要给 true 或 false";
        case UD_INT:
            if (const std::optional<int> number = Integer(value)) {
                result.number = *number;
                return {};
            }
            return "要给整数";
        case UD_DOUBLE:
        case UD_DATE_TIME: {
            std::optional<double> number = Number(value);
            if (!number && info.type == UD_DATE_TIME && text) {
                number = ParseDate(*text);
            }
            result.real = number.value_or(0);
            return number                          ? std::string()
                   : info.type == UD_DATE_TIME ? "日期时间要写成“2026-12-23 01:02:03”"
                                                   : "要给数值";
        }
        case UD_PICK_INT:
        case UD_PICK_SPEC_INT: {
            // UD_PICK_SPEC_INT 的 choices 是（数值，说明）相间，其他的下标就是数值。
            const bool pairs = info.type == UD_PICK_SPEC_INT;
            const std::size_t step = pairs ? 2 : 1;
            const std::size_t label = pairs ? 1 : 0;
            const std::optional<int> number = text ? std::nullopt : Integer(value);
            for (std::size_t i = 0; i + label < info.choices.size(); i += step) {
                const int each = pairs ? std::atoi(info.choices[i].c_str()) : static_cast<int>(i);
                if (text ? GbkToUtf8(info.choices[i + label]) == *text : number == each) {
                    result.number = each;
                    return {};
                }
            }
            return "只能是" + ChoiceList(info.choices, label, step) + "之一";
        }
        case UD_COLOR:
        case UD_COLOR_TRANS:
        case UD_COLOR_BACK: return text ? ParseColor(info.type, *text, result.number) : "要写成文本 #RRGGBB";
        case UD_FONT: return text ? ParseFont(*text, result.bytes) : "字体要写成文本，例如“宋体, 9, 粗体”";
        case UD_PIC:
        case UD_ICON:
        case UD_CURSOR:
        case UD_MUSIC:
            if (!text) {
                return "要给文件的完整路径，或者空文本表示去掉";
            }
            is_file = !text->empty() && *text != "无";
            result.bytes = is_file ? *text : std::string();
            return {};
        case UD_CUSTOMIZE:
            if (const auto* const list = std::get_if<std::vector<std::string>>(&value)) {
                std::vector<std::string> items;
                for (const std::string& item : *list) {
                    if (const std::string problem = ParseText(item, items.emplace_back()); !problem.empty()) {
                        return problem;
                    }
                }
                result.bytes = BuildTextList(items);
                return {};
            }
            return "要给文本的列表，例如 [\"甲\", \"乙\"]";
        default: return "这种属性不能直接写，可以用 copy_from 从同类组件复制";
    }
}

}  // namespace project
