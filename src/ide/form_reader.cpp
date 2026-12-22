#include "ide/form_reader.h"

#include <algorithm>
#include <cstring>
#include <map>
#include <utility>

#include "ide/form_access.h"

namespace project {

using namespace access;
using Reason = Error::Reason;

namespace {

// 推导窗口的事件绑定，追加到缓冲区。缓冲区不能为空指针，那样会清空并重建内存里的绑定。
const auto DeriveBindings = reinterpret_cast<void(__cdecl*)(const void* form, entries::Buffer*)>(0x4E6870);

constexpr std::uintptr_t kCommonEvents = 0x66DDA8;  // EVENT_INFO 数组，所有可视组件都有的事件
constexpr std::uintptr_t kCommonEventCount = 0x66DE98;

void CheckEntry() {
    // 防止入口被别的插件改过。文件本身的 SHA-256 已经在 Enable 里核对过。
    constexpr char kCode[] = "\x83\xEC\x24\x8B\x44\x24\x2C\x53\x55\x56\x8B\x74\x24\x34\x57\x85\xC0";
    if (std::memcmp(reinterpret_cast<const void*>(DeriveBindings), kCode, sizeof(kCode) - 1) != 0) {
        throw Error(Reason::kDisabled, "内部入口 0x004E6870 和预期不同，可能被其他插件改过，不能读取窗口");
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
                   ? LibraryText(reinterpret_cast<const EVENT_INFO*>(kCommonEvents)[index].m_szName)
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

void CopyBindings(const void* form, FormData& data) {
    entries::Buffer buffer;
    entries::InitBuffer(&buffer);
    DeriveBindings(form, &buffer);
    // 每条 4 个数：窗口、组件、事件号、子程序。
    std::map<std::uint32_t, std::string> names;
    const std::uint32_t count = buffer.length / 16;
    const auto* const found = reinterpret_cast<const std::uint32_t*>(buffer.data);
    for (std::uint32_t i = 0; i < count; ++i) {
        names[found[4 * i + 3]];
    }
    // 大工程有几千个子程序，逐个按编号查表太慢，所以一遍扫完。
    const Table subs(Part(kSubs));
    for (std::uint32_t i = 0; count && i < subs.count; ++i) {
        if (const auto name = names.find(subs.ids[i]); name != names.end()) {
            name->second = Text(subs.object(i), 0);
        }
    }
    for (std::uint32_t i = 0; i < count; ++i) {
        const std::uint32_t* const binding = found + 4 * i;
        const auto owner = std::ranges::find(data.ids, binding[1]);
        if (owner == data.ids.end()) {
            continue;
        }
        const auto type = Field<std::uint32_t>(data.records[static_cast<std::size_t>(owner - data.ids.begin())].data(), 0);
        const int event = static_cast<int>(binding[2]);
        data.bindings.push_back({binding[1], event, type == form_format::kMenuType ? std::string() : EventName(type, event),
                                 names[binding[3]], binding[3]});
    }
    entries::FreeBuffer(&buffer);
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
        if (const void* assembly = data.assembly_id ? Table(Part(kAssemblies)).find(data.assembly_id) : nullptr) {
            data.assembly = Text(assembly, 0);
        }
        data.designer_open = DesignerOpen(form);
        CopyRecords(form, data);
        CopyBindings(form, data);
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
