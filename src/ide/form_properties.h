#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "ide/project.h"

// 组件自己的属性，例如按钮的标题、列表框的项目。它们存在支持库的私有数据里，只有支持库自己能解释，
// 所以要通过支持库的接口来读。
//
// 设计器开着这个窗口时直接问活动组件；没有开着时在一个看不见的窗口里临时创建组件，读完就销毁，
// 和 IDE 打开设计器时的做法相同。
namespace project {

// 取自支持库的属性表（lib2.h 的 UD_*）。
struct PropertyInfo {
    int index;            // 在组件自己的属性里的序号，不含左边、顶边等 8 个固定属性
    std::string name;     // GBK
    short type;           // UD_*
    unsigned short state;  // UW_*
    std::vector<std::string> choices;  // GBK，只有供选择的属性才有。UD_PICK_SPEC_INT 是（数值，说明）相间
};

struct PropertyValue {
    bool known = false;  // 支持库没有给出这个值
    int number = 0;      // 整数、逻辑、选择、颜色
    double real = 0;     // 双精度小数、日期时间
    std::string bytes;   // 文本（GBK）、图片、字体等数据
    bool operator==(const PropertyValue&) const = default;
};

struct ComponentProperties {
    std::uint32_t id;
    std::vector<PropertyValue> values;  // 和 ComponentKind::properties 一一对应
};

struct ComponentKind {
    std::uint32_t type;
    std::vector<PropertyInfo> properties;
    std::vector<PropertyValue> defaults;  // 刚放到窗口上时的值
};

struct FormProperties {
    std::vector<ComponentKind> kinds;
    std::vector<ComponentProperties> components;
    std::vector<std::uint32_t> unreadable;  // 支持库没有载入，或者没能创建的组件
    // 本次没轮到的组件。一次占用主线程超过 budget_ms 就先停下，由调用者接着读。
    std::vector<std::uint32_t> remaining;
};

// 读取 components 里各个组件的属性，空表示全部。只能在 IDE 主线程调用，出错抛 Error。
FormProperties ReadFormProperties(PageId form, const std::vector<std::uint32_t>& components, int budget_ms);

// 写成给人看的文本（UTF-8）：颜色 #RRGGBB，字体“宋体, 9, 粗体”，列表 ["甲", "乙"]，认不出的数据只写字节数。
std::string FormatProperty(const PropertyInfo& info, const PropertyValue& value);

}  // namespace project
