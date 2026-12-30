#include "ide/form_reader.h"

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <map>
#include <utility>

#include "ide/form_access.h"

namespace project {

using namespace access;
using Reason = Error::Reason;

namespace {

// 检查一个子程序是不是窗口里某个组件的事件：名称、返回类型、参数个数和类型都要对。不是时返回空。
// 得到的是组件在窗口里的位置和事件号，前两个输出用不着，传空。
const auto MatchEvent =
    reinterpret_cast<const void*(__thiscall*)(const void* sub, void*, void*, int* event, std::uint32_t* index,
                                              const void* assembly, const void* form)>(ide_version::Moved(0x4EF050));

constexpr std::size_t kRecordName = 24;             // 组件名称在记录里的位置
constexpr std::uintptr_t kCommonEvents = 0x66DDA8;  // EVENT_INFO 数组，所有可视组件都有的事件
constexpr std::uintptr_t kCommonEventCount = 0x66DE98;

void CheckEntry() {
    // 防止入口被别的插件改过。第一次用到时 Enable 已经核对过，这里防的是后来才改的。
    constexpr char kCode[] = "\x6A\xFF\x68\xA0\x12\x5F\x00\x64\xA1\x00\x00\x00\x00\x50\x64\x89\x25";
    const bool same = ide_version::Current() != ide_version::Id::k595
                          ? entries::Unchanged(0x4EF050)
                          : std::memcmp(reinterpret_cast<const void*>(MatchEvent), kCode, sizeof(kCode) - 1) == 0;
    if (!same) {
        throw Error(Reason::kDisabled, "内部入口 0x004EF050 和预期不同，可能被其他插件改过，不能读取窗口");
    }
}

ComponentType Describe(std::uint32_t type) {
    const LIB_INFO* library = nullptr;
    const LIB_DATA_TYPE_INFO* info = FindComponentType(type, &library);
    if (!info) {
        return {};
    }
    const DWORD state = info->m_dwState;
    return {LibraryText(info->m_szName), LibraryText(library->m_szName), (state & LDT_IS_CONTAINER) != 0,
            (state & LDT_IS_TAB_UNIT) != 0, (state & LDT_IS_FUNCTION_PROVIDER) != 0, HasTabStop(state)};
}

std::string EventName(std::uint32_t type, int event) {
    if (event < 0) {
        const int index = -event - 1;
        return index < At<int>(kCommonEventCount)
                   ? LibraryText(reinterpret_cast<const EVENT_INFO*>(ide_version::Moved(kCommonEvents))[index].m_szName)
                   : std::string();
    }
    const LIB_DATA_TYPE_INFO* info = FindComponentType(type);
    if (!info || event >= info->m_nEventCount) {
        return {};
    }
    // 两种结构大小不同，开头的名称位置相同。一个组件的事件表只用一种。
    const bool version2 = info->m_pEventBegin->m_dwState & static_cast<DWORD>(EV_IS_VER2);
    const auto stride = version2 ? sizeof(EVENT_INFO2) : sizeof(EVENT_INFO);
    const char* const events = reinterpret_cast<const char*>(info->m_pEventBegin);
    return LibraryText(reinterpret_cast<const EVENT_INFO*>(events + stride * static_cast<std::size_t>(event))->m_szName);
}

void CopyRecords(const void* form, FormData& data) {
    const FormRecords records(form);
    for (std::uint32_t i = 0; i < records.count; ++i) {
        data.ids.push_back(records.ids[i]);
        data.records.emplace_back(records.at(i));
        const auto type = Field<std::uint32_t>(records.at(i).data(), 0);
        if (!data.types.contains(type)) {
            data.types.emplace(type, Describe(type));
        }
    }
}

// 只有一个组件的窗口，字段的位置和真的窗口相同，只有 MatchEvent 要用的几个。
struct SingleForm {
    std::uint32_t unused[3];
    const char* name;
    const char* comment;
    void* vtable;  // 从这里起是组件集合
    int count;
    entries::Buffer data;
};
static_assert(offsetof(SingleForm, name) == kFormName && offsetof(SingleForm, vtable) == kFormRecords);

// IDE 比较名称不分大小写，全角字母也是。
std::string Upper(std::string_view name) {
    std::string upper(name.size(), '\0');
    const int size = static_cast<int>(name.size());
    LCMapStringA(MAKELCID(MAKELANGID(LANG_CHINESE, SUBLANG_CHINESE_SIMPLIFIED), SORT_DEFAULT), LCMAP_UPPERCASE, name.data(), size,
                 upper.data(), size);
    return upper;
}

// “_组件名_事件名”里组件名的长度，不是这种写法时返回 0。以最后一个下划线为界，汉字的后一个字节不算。
std::size_t OwnerLength(std::string_view sub) {
    std::size_t last = 0;
    for (std::size_t i = 0; i < sub.size(); i += static_cast<unsigned char>(sub[i]) > 0x80 ? 2 : 1) {
        if (sub[i] == '_') {
            last = i;
        }
    }
    return last > 1 && sub[0] == '_' ? last - 1 : 0;
}

// 事件绑定，结果和先后都和 IDE 自己推导的（0x4E6870）相同。
//
// IDE 给每个子程序逐个比较组件的名称，几百个组件的窗口要十几毫秒。这里先按名称找到组件，再让 IDE 只对着它检查。
void CopyBindings(const void* form, const void* assembly, FormData& data) {
    const FormRecords records(form);
    std::map<std::string, std::uint32_t> places;  // 名称 → 组件的位置，重名时用前面的。窗口的名称优先
    places.emplace(Upper(data.name), 0);
    for (std::uint32_t i = 0; i < records.count; ++i) {
        places.emplace(Upper(records.at(i).data() + kRecordName), i);
    }
    SingleForm single{{}, data.name.c_str(), nullptr, Field<void*>(form, kFormRecords), 1, {}};
    std::uint32_t head[2];  // 编号和偏移。偏移从 head 的末尾数起，指向真正的那条记录
    single.data.data = reinterpret_cast<char*>(head);
    single.data.length = sizeof(head);

    SubFinder find;
    for (std::uint32_t i = 0; i < Field<std::uint32_t>(assembly, 0x3C) / 4; ++i) {
        const std::uint32_t id = Field<const std::uint32_t*>(assembly, 0x34)[i];
        const void* const sub = find(id);
        const std::string_view name = sub ? Text(sub, 0) : std::string_view();
        const std::size_t owner = OwnerLength(name);
        const auto place = owner ? places.find(Upper(name.substr(1, owner))) : places.end();
        if (place == places.end()) {
            continue;
        }
        const std::string_view record = records.at(place->second);
        head[0] = records.ids[place->second];
        head[1] = static_cast<std::uint32_t>(record.data() - sizeof(std::uint32_t) - reinterpret_cast<const char*>(head + 2));
        int event = 0;
        std::uint32_t index = 0;
        const auto type = Field<std::uint32_t>(record.data(), 0);
        const bool menu = type == form_format::kMenuType;
        if (MatchEvent(sub, nullptr, nullptr, &event, &index, assembly, &single) && !(menu && event)) {
            data.bindings.push_back({head[0], event, menu ? std::string() : EventName(type, event), std::string(name), id});
        }
    }
}

}  // namespace

FormData ReadForm(PageId id) {
    CheckAccess();
    CheckEntry();
    FormData data{};
    bool found = false;
    Protect("读取窗口", [&] {
        const void* form = FindForm(id);
        if (!form) {
            return;
        }
        found = true;
        data.id = id.object;
        data.name = Text(form, kFormName);
        data.comment = Text(form, kFormComment);
        data.assembly_id = Field<std::uint32_t>(form, kFormAssembly);
        const Libraries libraries;
        data.session = Text(kProject, kPath);
        data.session.append(reinterpret_cast<const char*>(libraries.list), static_cast<std::size_t>(libraries.count) * sizeof(void*));
        data.designer_open = DesignerOpen(form);
        CopyRecords(form, data);
        if (const void* assembly = data.assembly_id ? Table(Part(kAssemblies)).find(data.assembly_id) : nullptr) {
            data.assembly = Text(assembly, 0);
            CopyBindings(form, assembly, data);
        }
    });
    if (!found) {
        throw Error(Reason::kNotFound, "找不到这个窗口，它可能已经被删除，请重新列出页");
    }
    return data;
}

Form ParseForm(const FormData& data) {
    Form form;
    for (std::size_t i = 0; i < data.ids.size(); ++i) {
        FormItem item;
        if (!form_format::Parse(data.records[i], item)) {
            throw Error(Reason::kUnsupported, "窗口里有认不出的数据，不能读取");
        }
        item.id = data.ids[i];
        std::string().swap(item.data);
        (item.is_menu() ? form.menus : form.components).push_back(std::move(item));
    }
    for (FormItem& item : form.components) {
        const auto parent = std::ranges::find(form.components, item.parent, &FormItem::id);
        if (item.parent != 0 && parent != form.components.end() && data.types.at(parent->type).tabs) {
            item.tab = form_format::TabOf(*parent, item.id);
        }
    }
    return form;
}

}  // namespace project
