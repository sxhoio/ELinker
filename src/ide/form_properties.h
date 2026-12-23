#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "ide/form_reader.h"
#include "ide/project.h"

// 组件自己的属性，例如按钮的标题、列表框的项目。它们存在支持库的私有数据里，只有支持库自己能解释，
// 所以要通过支持库的接口来读。
//
// 设计器开着这个窗口时直接问活动组件；没有开着时在一个看不见的窗口里临时创建组件，读完就销毁，
// 和 IDE 打开设计器时的做法相同。
//
// 临时创建很慢（每个约 0.3 毫秒），扩展界面支持库的编辑框、组合框每次还会漏几 KB 内存，所以记住读出的属性。
// 按组件类型和私有数据的完整内容（SHA-256）记：同样的数据，读出来总是一样，和编号、大小、在哪个窗口都无关，
// 所以不会读到旧内容。每个组件只记几十到几百字节，换工程或者太多时清空。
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
    const void* definition;  // 支持库里的类型定义，只用来认出是不是同一种
    std::vector<PropertyInfo> properties;
    std::vector<PropertyValue> defaults;  // 刚放到窗口上时的值
};

struct FormProperties {
    std::vector<ComponentKind> kinds;
    std::vector<ComponentProperties> components;
    std::vector<std::uint32_t> unreadable;  // 支持库没有载入，或者没能创建的组件
};

// 窗口用到的每一种组件有哪些属性，defaults 还是空的。只能在 IDE 主线程调用，出错抛 Error。
std::vector<ComponentKind> DescribeKinds(const FormData& data);

// 读取一个窗口里组件的属性。先在任意线程创建，再在主线程反复调用 Read 直到 done，最后在任意线程 Take。
class PropertyReader {
public:
    // digests 是每条记录里私有数据的 SHA-256，和 data.ids 一一对应。wanted 是要读的组件，空表示全部。
    // data 要一直留到 Take 以后。
    PropertyReader(const FormData& data, const std::vector<std::string>& digests, std::vector<ComponentKind> kinds,
                   const std::vector<std::uint32_t>& wanted);
    bool done() const { return next_ == missing_.size(); }
    // 占用主线程超过 budget_ms 就先停下。出错抛 Error。
    void Read(int budget_ms);
    FormProperties Take();

private:
    struct Unit {
        std::uint32_t id;
        std::size_t kind;
        int width;
        int height;
        std::string_view data;
        std::string key;  // 类型和数据，相同的只读一次
        bool live;        // 问设计器里的活动组件，不记着
    };

    const FormData& data_;
    FormProperties result_;
    std::vector<Unit> defaults_;        // 用到的每一种组件一个，读它的默认值
    std::vector<Unit> units_;           // 要读的组件
    std::vector<const Unit*> missing_;  // 其中没有记着、要到主线程读的
    std::size_t next_ = 0;
    std::map<std::string, std::string> found_;  // key → 压紧的属性值，读不到时是空的
};

// 写成给人看的文本（UTF-8）：颜色 #RRGGBB，字体“宋体, 9, 粗体”，列表 ["甲", "乙"]，认不出的数据只写字节数。
std::string FormatProperty(const PropertyInfo& info, const PropertyValue& value);

}  // namespace project
