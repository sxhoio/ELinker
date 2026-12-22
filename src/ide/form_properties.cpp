#include "ide/form_properties.h"

#include <windows.h>
#include <commctrl.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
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

std::optional<std::string_view> FindRecord(const FormRecords& records, std::uint32_t id) {
    for (std::uint32_t i = 0; i < records.count; ++i) {
        if (records.ids[i] == id) {
            return records.at(i);
        }
    }
    return std::nullopt;
}

std::vector<std::uint32_t> AllComponents(const FormRecords& records) {
    std::vector<std::uint32_t> ids;
    for (std::uint32_t i = 0; i < records.count; ++i) {
        if (Field<std::uint32_t>(records.at(i).data(), 0) != form_format::kMenuType) {
            ids.push_back(records.ids[i]);
        }
    }
    return ids;
}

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

FormProperties ReadFormProperties(PageId id, const std::vector<std::uint32_t>& components, int budget_ms) {
    CheckAccess();
    FormProperties result;
    bool found = false;
    Protect("读取组件属性", [&] {
        const void* form = FindForm(id);
        if (!form) {
            return;
        }
        found = true;
        const ULONGLONG begin = GetTickCount64();
        const FormRecords records(form);
        const bool live = DesignerOpen(form);
        const std::vector<std::uint32_t> wanted = components.empty() ? AllComponents(records) : components;
        Host host;
        for (std::size_t i = 0; i < wanted.size(); ++i) {
            if (i > 0 && GetTickCount64() - begin >= static_cast<ULONGLONG>(budget_ms)) {
                result.remaining.assign(wanted.begin() + static_cast<std::ptrdiff_t>(i), wanted.end());
                break;
            }
            const auto record = FindRecord(records, wanted[i]);
            form_format::Item item;
            const LIB_DATA_TYPE_INFO* const type =
                record && form_format::Parse(*record, item) && !item.is_menu() ? FindComponentType(item.type) : nullptr;
            if (!type) {
                result.unreadable.push_back(wanted[i]);
                continue;
            }
            auto kind = std::ranges::find(result.kinds, item.type, &ComponentKind::type);
            if (kind == result.kinds.end()) {
                ComponentKind added{item.type, Describe(*type), {}};
                added.defaults = TryRead(*type, added.properties, [&] {
                    return host.Create(*type, {}, id.object, wanted[i], item.width, item.height);
                });
                added.defaults.resize(added.properties.size());
                result.kinds.push_back(std::move(added));
                kind = result.kinds.end() - 1;
            }
            std::vector<PropertyValue> values = TryRead(*type, kind->properties, [&] {
                return live && item.live ? item.live
                                         : host.Create(*type, item.data, id.object, wanted[i], item.width, item.height);
            });
            if (values.size() != kind->properties.size()) {
                result.unreadable.push_back(wanted[i]);
                continue;
            }
            result.components.push_back({wanted[i], std::move(values)});
        }
    });
    if (!found) {
        throw Error(Reason::kNotFound, "找不到这个窗口，它可能已经被删除，请重新列出页");
    }
    return result;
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
