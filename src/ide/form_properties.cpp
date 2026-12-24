#include "ide/form_properties.h"

#include <windows.h>
#include <commctrl.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <optional>
#include <string_view>
#include <utility>

#include "ide/form_access.h"
#include "ide/form_format.h"
#include "ide/form_units.h"
#include "ide/gbk.h"

namespace project {

using namespace access;
using namespace units;
using Reason = Error::Reason;

namespace {

// 取得组件并读出全部属性，不成功时返回空。第三方支持库在这里出错只影响这一个组件，不能连累整个读写功能，
// 所以单独保护。
template <class GetUnit>
std::vector<PropertyValue> TryRead(const LIB_DATA_TYPE_INFO& type, const std::vector<PropertyInfo>& properties,
                                   GetUnit get_unit) {
    std::vector<PropertyValue> values;
    const DWORD code = guard::Run([&] {
        if (const HUNIT unit = get_unit()) {
            values = ReadValues(type, properties, unit);
        }
    });
    return code == 0 ? values : std::vector<PropertyValue>();
}

// 设计器里的活动组件，没有或者已经不在了时返回 0。
HUNIT ActiveUnit(const void* form, std::uint32_t id, std::uint32_t type) {
    const FormRecords records(form);
    for (std::uint32_t i = 0; i < records.count; ++i) {
        form_format::Item item;
        if (records.ids[i] == id && form_format::Parse(records.at(i), item) && item.type == type) {
            return IsAlive(item.live) ? item.live : 0;
        }
    }
    return 0;
}

// ---------------------------------------------------------------- 记住读出的属性

// 压紧的属性值：每个值先是 1 字节种类，后面是内容。图片这类长的内容本来就在组件的私有数据里，只记位置。
enum Packed : char { kUnknown, kZero, kNumber, kReal, kBytes, kInData };

template <class T>
void Put(std::string& out, const T& value) {
    out.append(reinterpret_cast<const char*>(&value), sizeof(value));
}

template <class T>
T Get(const char*& at) {
    T value;
    std::memcpy(&value, at, sizeof(value));
    at += sizeof(value);
    return value;
}

std::string Pack(const std::vector<PropertyValue>& values, std::string_view data) {
    std::string out;
    for (const PropertyValue& value : values) {
        if (!value.bytes.empty()) {
            const std::size_t place = value.bytes.size() > 2 * sizeof(std::uint32_t) ? data.find(value.bytes) : data.npos;
            out += place == data.npos ? kBytes : kInData;
            Put(out, value.bytes.size());
            if (place == data.npos) {
                out += value.bytes;
            } else {
                Put(out, place);
            }
        } else if (value.real != 0) {
            out += kReal;
            Put(out, value.real);
        } else if (value.number != 0) {
            out += kNumber;
            Put(out, value.number);
        } else {
            out += value.known ? kZero : kUnknown;
        }
    }
    return out;
}

std::vector<PropertyValue> Unpack(const std::string& packed, std::string_view data) {
    std::vector<PropertyValue> values;
    for (const char *at = packed.data(), *const end = at + packed.size(); at != end;) {
        PropertyValue& value = values.emplace_back();
        const char kind = *at++;
        value.known = kind != kUnknown;
        if (kind == kNumber) {
            value.number = Get<int>(at);
        } else if (kind == kReal) {
            value.real = Get<double>(at);
        } else if (kind == kBytes) {
            const auto size = Get<std::size_t>(at);
            value.bytes.assign(at, size);
            at += size;
        } else if (kind == kInData) {
            const auto size = Get<std::size_t>(at);
            value.bytes = data.substr(Get<std::size_t>(at), size);
        }
    }
    return values;
}

constexpr std::size_t kLargestMemory = 1 << 20;  // 大约记到这么多字节就清空重来
constexpr std::size_t kNodeSize = 100;           // 每一条除了内容以外占的内存，大约

struct Memory {
    std::mutex mutex;
    std::string session;  // 记的是哪个工程的
    std::size_t size = 0;
    std::map<std::string, std::string> values;
};
Memory g_memory;

// ---------------------------------------------------------------- 写成文本

std::string Quote(std::string_view gbk) {
    std::string quoted = "\"";
    for (const char c : GbkToUtf8(gbk)) {
        switch (c) {
            case '"': quoted += "\\\""; break;
            case '\\': quoted += "\\\\"; break;
            case '\r': quoted += "\\r"; break;
            case '\n': quoted += "\\n"; break;
            case '\t': quoted += "\\t"; break;
            default: quoted += c; break;
        }
    }
    return quoted + "\"";
}

std::string Color(short type, int value) {
    if (type != UD_COLOR && value == static_cast<int>(CLR_DEFAULT)) {
        return type == UD_COLOR_TRANS ? "透明" : "默认";
    }
    char text[16];
    std::snprintf(text, sizeof(text), "#%02X%02X%02X", GetRValue(value), GetGValue(value), GetBValue(value));
    return text;
}

std::string Font(const std::string& bytes) {
    LOGFONTA font{};
    std::memcpy(&font, bytes.data(), std::min(bytes.size(), sizeof(font)));
    std::string text = GbkToUtf8(std::string_view(font.lfFaceName, strnlen(font.lfFaceName, LF_FACESIZE)));
    // 高度是像素，按 96 DPI 换算成磅。取整以后写回去会差一个像素时带上小数，例如常见的 14 像素是 10.5 磅。
    const int pixels = std::abs(font.lfHeight);
    const long points = std::lround(pixels * 72.0 / 96.0);
    char size[40];
    std::snprintf(size, sizeof(size), ", %g", std::lround(points * 96.0 / 72.0) == pixels ? points : pixels * 72.0 / 96.0);
    text += size;
    if (font.lfWeight >= FW_BOLD) {
        text += ", 粗体";
    }
    if (font.lfItalic) {
        text += ", 斜体";
    }
    if (font.lfUnderline) {
        text += ", 下划线";
    }
    if (font.lfStrikeOut) {
        text += ", 删除线";
    }
    return text;
}

// 核心库的列表项目、选择夹的子夹等：2 字节个数（超过 65534 时写 FFFF，再写 4 字节个数），每项是 4 字节长度和内容。
// 认不出时返回空。
std::optional<std::string> TextList(std::string_view bytes) {
    bool ok = true;
    const auto number = [&](std::size_t size) {
        std::uint32_t value = 0;
        ok = ok && bytes.size() >= size;
        if (ok) {
            std::memcpy(&value, bytes.data(), size);
            bytes.remove_prefix(size);
        }
        return value;
    };
    std::uint32_t count = number(2);
    if (count == 0xFFFF) {
        count = number(4);
    }
    std::string text;
    for (std::uint32_t i = 0; ok && i < count; ++i) {
        const std::uint32_t size = number(4);
        ok = ok && size <= bytes.size() && bytes.substr(0, size).find('\0') == std::string_view::npos;
        if (ok) {
            text += (text.empty() ? "" : ", ") + Quote(bytes.substr(0, size));
            bytes.remove_prefix(size);
        }
    }
    return ok && bytes.empty() ? std::optional("[" + text + "]") : std::nullopt;
}

}  // namespace

std::vector<ComponentKind> DescribeKinds(const FormData& data) {
    CheckAccess();
    std::vector<ComponentKind> kinds;
    Protect("读取组件属性", [&] {
        for (const auto& [number, unused] : data.types) {
            const LIB_DATA_TYPE_INFO* const type = number == form_format::kMenuType ? nullptr : FindComponentType(number);
            if (type) {
                kinds.push_back({number, type, Describe(*type), {}});
            }
        }
    });
    return kinds;
}

PropertyReader::PropertyReader(const FormData& data, const std::vector<std::string>& digests, std::vector<ComponentKind> kinds,
                               const std::vector<std::uint32_t>& wanted)
    : data_(data) {
    result_.kinds = std::move(kinds);
    std::vector<char> used(result_.kinds.size(), 0);
    for (std::size_t i = 0; i < data.ids.size(); ++i) {
        const std::uint32_t id = data.ids[i];
        const std::string_view record = data.records[i];
        form_format::Item item;
        if ((!wanted.empty() && std::ranges::find(wanted, id) == wanted.end()) || !form_format::Parse(record, item) ||
            item.is_menu()) {
            continue;
        }
        const auto kind = std::ranges::find(result_.kinds, item.type, &ComponentKind::type);
        if (kind == result_.kinds.end()) {
            result_.unreadable.push_back(id);
            continue;
        }
        const auto place = static_cast<std::size_t>(kind - result_.kinds.begin());
        std::string key;
        Put(key, kind->definition);
        if (!used[place]) {
            used[place] = 1;
            defaults_.push_back({id, place, item.width, item.height, {}, key, false});
        }
        if (data.designer_open) {
            key = "live" + std::to_string(id);
        } else if (!item.data.empty()) {  // 没有私有数据的就是默认的组件，和上面那一个相同
            key += digests[i];
        }
        units_.push_back({id, place, item.width, item.height, record.substr(record.size() - item.data.size()), key,
                          data.designer_open});
    }
    const std::lock_guard lock(g_memory.mutex);
    if (g_memory.session != data.session) {
        g_memory.session = data.session;
        g_memory.values.clear();
        g_memory.size = 0;
    }
    for (const std::vector<Unit>* const list : {&defaults_, &units_}) {
        for (const Unit& unit : *list) {
            const auto [found, added] = found_.try_emplace(unit.key);
            if (!added) {
                continue;
            }
            if (const auto known = g_memory.values.find(unit.key); known != g_memory.values.end()) {
                found->second = known->second;
            } else {
                missing_.push_back(&unit);
            }
        }
    }
}

void PropertyReader::Read(int budget_ms) {
    CheckAccess();
    Protect("读取组件属性", [&] {
        const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(budget_ms);
        const void* const form = FindForm({PageType::kForm, data_.id});
        const bool live = data_.designer_open && form && DesignerOpen(form);
        Host host;
        while (!done() && std::chrono::steady_clock::now() < end) {
            const Unit& unit = *missing_[next_++];
            const ComponentKind& kind = result_.kinds[unit.kind];
            const LIB_DATA_TYPE_INFO* const type = FindComponentType(kind.type);
            if (type != kind.definition) {
                continue;  // 刚刚换了工程或者支持库
            }
            const std::vector<PropertyValue> values = TryRead(*type, kind.properties, [&] {
                const HUNIT active = live && unit.live ? ActiveUnit(form, unit.id, kind.type) : 0;
                return active ? active : host.Create(*type, unit.data, data_.id, unit.width, unit.height);
            });
            if (values.size() == kind.properties.size()) {
                found_[unit.key] = Pack(values, unit.data);
            }
        }
    });
}

FormProperties PropertyReader::Take() {
    {
        const std::lock_guard lock(g_memory.mutex);
        std::size_t added = 0;
        for (const Unit* const unit : missing_) {
            added += unit->live ? 0 : kNodeSize + unit->key.size() + found_[unit->key].size();
        }
        if (g_memory.session != data_.session || g_memory.size + added > kLargestMemory) {
            g_memory.values.clear();
            g_memory.size = 0;
            g_memory.session = data_.session;
        }
        for (const Unit* const unit : missing_) {
            const std::string& packed = found_[unit->key];
            const std::size_t size = kNodeSize + unit->key.size() + packed.size();
            if (!unit->live && !packed.empty() && g_memory.size + size <= kLargestMemory &&
                g_memory.values.try_emplace(unit->key, packed).second) {
                g_memory.size += size;
            }
        }
    }
    for (const Unit& unit : defaults_) {
        ComponentKind& kind = result_.kinds[unit.kind];
        kind.defaults = Unpack(found_[unit.key], unit.data);
        kind.defaults.resize(kind.properties.size());
    }
    for (const Unit& unit : units_) {
        const std::string& packed = found_[unit.key];
        if (packed.empty() && !result_.kinds[unit.kind].properties.empty()) {
            result_.unreadable.push_back(unit.id);
        } else {
            result_.components.push_back({unit.id, Unpack(packed, unit.data)});
        }
    }
    return std::move(result_);
}

std::string FormatProperty(const PropertyInfo& info, const PropertyValue& value) {
    if (!value.known) {
        return "（读不到）";
    }
    if (IsText(info.type)) {
        return Quote(value.bytes);
    }
    char number[40];
    switch (info.type) {
        case UD_BOOL: return value.number ? "真" : "假";
        case UD_DOUBLE:
        case UD_DATE_TIME:
            std::snprintf(number, sizeof(number), "%.15g", value.real);
            return number;
        case UD_COLOR:
        case UD_COLOR_TRANS:
        case UD_COLOR_BACK: return Color(info.type, value.number);
        case UD_FONT: return value.bytes.empty() ? "默认" : Font(value.bytes);
        case UD_PICK_INT:
            return value.number >= 0 && static_cast<std::size_t>(value.number) < info.choices.size()
                       ? GbkToUtf8(info.choices[static_cast<std::size_t>(value.number)])
                       : std::to_string(value.number);
        case UD_PICK_SPEC_INT:
            for (std::size_t i = 0; i + 1 < info.choices.size(); i += 2) {
                if (info.choices[i] == std::to_string(value.number)) {
                    return GbkToUtf8(info.choices[i + 1]);
                }
            }
            return std::to_string(value.number);
        case UD_CUSTOMIZE:
            if (const auto list = TextList(value.bytes)) {
                return *list;
            }
            [[fallthrough]];
        case UD_PIC:
        case UD_ICON:
        case UD_CURSOR:
        case UD_MUSIC:
        case UD_IMAGE_LIST:
            return value.bytes.empty() ? "无" : "（" + std::to_string(value.bytes.size()) + " 字节）";
        default: return std::to_string(value.number);
    }
}

}  // namespace project
