#pragma once

#include <windows.h>

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "ide/form_access.h"
#include "ide/form_properties.h"

// 读写组件自己的属性时共用：支持库的接口，以及临时创建组件用的看不见的窗口。只能在主线程使用，要放在 guard::Run 里。
namespace project::units {

// 组件自己的属性里，值是文本的那些类型。
bool IsText(short type);

template <class Function>
Function Interface(const LIB_DATA_TYPE_INFO& type, int number) {
    return type.m_pfnGetInterface ? reinterpret_cast<Function>(type.m_pfnGetInterface(number)) : nullptr;
}

std::vector<PropertyInfo> Describe(const LIB_DATA_TYPE_INFO& type);

// 和 properties 一一对应。
std::vector<PropertyValue> ReadValues(const LIB_DATA_TYPE_INFO& type, const std::vector<PropertyInfo>& properties, HUNIT unit);

// 用来临时创建组件的看不见的窗口，第一次用到时才建。组件都是它的子窗口，随它一起销毁。
class Host {
public:
    Host() = default;
    ~Host();
    Host(const Host&) = delete;
    Host& operator=(const Host&) = delete;

    // data 为空时得到默认的组件。失败返回 0。
    HUNIT Create(const LIB_DATA_TYPE_INFO& type, std::string_view data, std::uint32_t form, std::uint32_t id, int width,
                 int height);

private:
    HWND window_ = nullptr;
    UINT next_id_ = 1000;
};

}  // namespace project::units
