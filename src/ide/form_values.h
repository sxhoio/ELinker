#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "ide/form_properties.h"
#include "ide/form_writer.h"

// 改组件自己的属性。属性存在支持库的私有数据里，所以由支持库自己改：在看不见的窗口里按原来的数据临时创建组件，
// 改属性，取回新的数据。这个过程不碰工程，出错时工程没有任何改动。
namespace project {

// 能放到窗口上的一种组件，也包括窗口自己和菜单。名称都是 GBK。
struct ComponentClass {
    struct Event {
        std::string name;
        std::string parameters;  // 例如“横向位置: 整数型, 纵向位置: 整数型”
        std::string result;      // 返回类型，没有时为空
        bool hidden;             // 支持库标明不给用户用的
    };
    std::uint32_t type;
    std::string name;
    std::string library;
    bool container;
    bool tabs;
    bool invisible;  // 时钟这类功能组件
    bool tab_stop;   // 刚放到窗口上时可停留焦点
    bool covers_window;  // 扩展界面的“窗口EX”，见 units::CoversWindow
    std::vector<PropertyInfo> properties;
    std::vector<Event> events;  // 下标就是事件号
};

struct ComponentClasses {
    std::vector<ComponentClass> classes;
    std::vector<ComponentClass::Event> common_events;  // 第 i 个的事件号是 -1 - i。功能组件没有
    std::vector<std::string> hot_keys;                 // 菜单快捷键的名称，下标就是记录里的数值，第一个表示没有
};
// 以下三个只能在主线程调用，出错抛 Error。
ComponentClasses ListComponentClasses();
// 只要一种组件能绑定的事件（包括通用事件），或者只要快捷键时，用这两个，比上面的快几十倍。
std::vector<ComponentClass::Event> ListEvents(std::uint32_t type);
std::vector<std::string> ListHotKeys();

// 一个组件现在的数据。
//
// container 和 inside 只在支持库自己记子夹归属时填（见 form_plan.cpp 的 OwnTabs）：组件在这种选择夹里时，container 是那个
// 选择夹；组件自己是这种选择夹时，inside 是里面的组件，从最下层开始。归属要有上下级才给得出来，ChangeProperties 会把它们一起
// 临时创建，只取这个组件自己的数据。
struct UnitData {
    std::uint32_t form;
    std::uint32_t id;
    std::uint32_t type;
    int width;
    int height;
    std::string data;
    std::vector<UnitData> container;  // 最多一个
    std::vector<UnitData> inside;
};
struct PropertyEdit {
    int index;  // PropertyInfo::index
    PropertyValue value;
};
struct ChangedData {
    std::string data;
    std::vector<int> linked;  // 没有要求改，但支持库连带改了的属性
    int failed = -1;          // 支持库没有接受 edits 里的第几项
    PropertyValue actual;     // failed 不为 -1 时，支持库得到的值
};
// 都只能在主线程调用。支持库出错时抛 kUnsupported，只影响这一个组件。
ChangedData ChangeProperties(const UnitData& unit, const std::vector<PropertyEdit>& edits);
std::vector<PropertyValue> ReadProperties(const UnitData& unit);
int CountTabs(const UnitData& unit);  // 选择夹有几个子夹

// 把设计器里的活动组件 live 就地改成和重新创建的一样，它现在的数据是 unit.data，要改成 data。做不到时返回 false。
// 只能在主线程调用，不抛异常。
bool ChangeLiveUnit(const UnitData& unit, const std::string& data, std::uint32_t live);

// 把调用者给的值换成支持库要的值，写法见 form_writer.h 的 forms::Value。不合法时返回说明（UTF-8），成功返回空。
// 图片、声音这类要读文件的，result.bytes 得到的是路径，is_file 为 true，由调用者换成文件内容。可以在任意线程调用。
std::string ParseValue(const PropertyInfo& info, const forms::Value& value, PropertyValue& result, bool& is_file);

// 整段文字是不是一个小数，不是时返回空。小数点总是“.”，不受进程的区域设置影响。
std::optional<double> ParseNumber(const std::string& text);

// 列表项目、子夹这类文本的列表。
std::string BuildTextList(const std::vector<std::string>& gbk);

// 支持库读回来的值是不是同一个。字体名后面是没有初始化的内存，不比较。
bool SameValue(short type, const PropertyValue& a, const PropertyValue& b);

}  // namespace project
