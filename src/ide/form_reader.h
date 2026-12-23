#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "ide/form_format.h"
#include "ide/project.h"

// 读取窗口：组件、菜单、层级和事件绑定。全程只读，不打开也不切换设计器，不改撤销记录。
// 设计器开着时，IDE 每次修改都立即写回同一份数据，所以读法完全一样。
//
namespace project {

// 事件绑定。易语言按子程序名称（_组件名_事件名）和参数推导，工程里没有单独保存。
struct FormBinding {
    std::uint32_t component;  // 组件或菜单的编号
    int event;                // 不小于 0 是这种组件自己的事件，小于 0 是通用事件，菜单固定为 0
    std::string event_name;   // GBK，菜单为空
    std::string sub;          // GBK，处理它的子程序
    std::uint32_t sub_id = 0;
};

struct ComponentType {
    std::string name;     // GBK，例如“按钮”。支持库没有载入时为空
    std::string library;  // GBK，支持库的名称
    bool container;       // 可以放别的组件
    bool tabs;            // 选择夹，子组件分属各个子夹
    bool invisible;       // 时钟这类没有外形的功能组件，固定 32×32
    bool tab_stop = true;  // 刚放到窗口上时可停留焦点
};

// 在主线程取出的原始数据，之后可以在任意线程解析。
struct FormData {
    std::uint32_t id;
    std::string name;               // GBK
    std::string comment;            // GBK
    std::uint32_t assembly_id = 0;  // 窗口程序集的编号，没有则为 0
    std::string assembly;           // GBK，窗口程序集的名称
    bool designer_open = false;     // 设计器正开着这个窗口
    std::string session;            // 工程的路径和它用的支持库，变了就说明换了工程，只用来比较
    std::vector<std::uint32_t> ids;
    std::vector<std::string> records;            // 和 ids 一一对应
    std::map<std::uint32_t, ComponentType> types;  // 用到的每一种组件
    std::vector<FormBinding> bindings;
};

struct FormItem : form_format::Item {
    std::uint32_t id = 0;
    int tab = -1;  // 在父选择夹的第几个子夹里，从 0 数起；父组件不是选择夹时为 -1
};

struct Form {
    std::vector<FormItem> menus;       // 按显示的先后
    std::vector<FormItem> components;  // 第一个是窗口自己；其余按叠放次序，后面的在下层
};

// 只能在 IDE 主线程调用，出错抛 Error。
FormData ReadForm(PageId id);

// 可以在任意线程调用。有认不出的记录时抛 Error。私有数据可能有几 MB，只留在 records 里，得到的 data 都是空的。
Form ParseForm(const FormData& data);

}  // namespace project
