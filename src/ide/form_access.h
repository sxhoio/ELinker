#pragma once

#include <epl_sdk.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "ide/access.h"
#include "ide/entries.h"

// 读取窗口的几个文件共用：窗口的组件集合、组件类型和设计器。只能在主线程使用，要放在 Protect 里。
namespace project::access {

constexpr std::size_t kFormName = 0x0C;
constexpr std::size_t kFormComment = 0x10;
constexpr std::size_t kFormAssembly = 0x08;
constexpr std::size_t kFormRecords = 0x14;

inline const void* FindForm(PageId id) {
    return id.type == PageType::kForm ? Table(Part(kForms)).find(id.object) : nullptr;
}

// 窗口的组件和菜单，格式见 form_format.h。前面是 count 个编号，后面是 count 个偏移和各条记录。
struct FormRecords {
    explicit FormRecords(const void* form) {
        const void* const collection = &Field<std::byte>(form, kFormRecords);
        count = static_cast<std::uint32_t>(RecordCount(collection));
        ids = count ? Field<const std::uint32_t*>(collection, 0x10) : nullptr;
    }
    std::string_view at(std::uint32_t index) const {
        const char* const record = reinterpret_cast<const char*>(ids + 2 * count) + ids[count + index];
        return {record + 4, Field<std::uint32_t>(record, 0)};
    }
    std::uint32_t count;
    const std::uint32_t* ids;
};

// 组件类型的定义。type 的高 16 位是支持库在工程里的序号，低 16 位是类型的序号。支持库没有载入时返回空。
inline const LIB_DATA_TYPE_INFO* FindComponentType(std::uint32_t type, const LIB_INFO** library = nullptr) {
    constexpr std::size_t kProjectLibraries = 0xAC;  // 工程按自己的编号排的 LIB_INFO*
    constexpr std::size_t kProjectLibraryCount = 0xB0;
    const int library_index = HIWORD(type) - 1;
    const int type_index = LOWORD(type) - 1;
    if (library_index < 0 || library_index >= Field<int>(kProject, kProjectLibraryCount)) {
        return nullptr;
    }
    const LIB_INFO* const info = Field<const LIB_INFO* const*>(kProject, kProjectLibraries)[library_index];
    if (!info || !info->m_pDataType || type_index < 0 || type_index >= info->m_nDataTypeCount) {
        return nullptr;
    }
    if (library) {
        *library = info;
    }
    return &info->m_pDataType[type_index];
}

// 这种组件刚放到窗口上时可不可以停留焦点，和 IDE 新建组件时一样。
inline bool HasTabStop(DWORD state) {
    return (state & (LDT_IS_FUNCTION_PROVIDER | LDT_CANNOT_GET_FOCUS | LDT_DEFAULT_NO_TABSTOP)) == 0;
}

// 支持库里的字符串。空指针当作空串，太长的截断。
inline std::string LibraryText(const char* text) {
    return reinterpret_cast<std::uintptr_t>(text) < 0x10000 ? std::string() : std::string(text, strnlen(text, 200));
}

// 设计器是不是正开着这个窗口。
inline bool DesignerOpen(const void* form) {
    void* const* const editors = At<void* const*>(0x675B34);
    for (int i = 0; i < At<int>(0x675B38); ++i) {
        const auto& view = Field<const entries::PageView>(editors[i], 0);
        if (view.type == static_cast<std::uint32_t>(PageType::kForm) && view.form == form) {
            return true;
        }
    }
    return false;
}

}  // namespace project::access
