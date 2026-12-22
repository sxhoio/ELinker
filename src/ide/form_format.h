#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

// 窗口里组件和菜单记录的原始格式。不接触 IDE，可以在任意线程使用。
//
//   4 字节类型，20 字节保留，名称、备注（各以 0 结尾），然后：
//   组件：4 字节活动组件指针，左边、顶边、宽度、高度各 4 字节，4 字节保留，4 字节父组件编号，
//         子组件个数和编号，鼠标指针的长度和数据，标记（以 0 结尾），4 字节保留，4 字节状态，4 字节停留顺序，
//         事件个数和（事件号，子程序编号），20 字节保留，余下全部是支持库的私有属性数据
//   菜单：快捷键、层次、状态各 4 字节，标题（以 0 结尾），20 字节保留
//
// 集合里的先后：第一条是窗口自己；其余的里面，菜单总是连在一起，但前后都可能有组件，因为 IDE 把新组件插在第 1 条的位置。
// 同一个容器里的组件，越靠后的显示在越下层。
namespace form_format {

constexpr std::uint32_t kWindowType = 0x10001;
constexpr std::uint32_t kMenuType = 0x10003;

// 组件的状态。菜单的状态是另一套，见 MenuState。
enum State : std::uint32_t {
    kVisible = 0x01,
    kDisabled = 0x02,
    kTabStop = 0x04,
    kLocked = 0x10,  // 设计时锁定位置
};

enum MenuState : std::uint32_t {
    kMenuHidden = 0x01,
    kMenuDisabled = 0x02,
    kMenuChecked = 0x04,
};

// 一条记录。文本都是 GBK 原始字节。
struct Item {
    std::uint32_t type = 0;  // 高 16 位是支持库在工程里的序号，低 16 位是类型在支持库里的序号，都从 1 开始
    std::string name;        // 窗口自己的记录没有名称
    std::string comment;
    std::uint32_t state = 0;

    // 组件
    std::uint32_t live = 0;  // 设计器里的活动组件。设计器没有打开时可能是失效的旧值，不能使用
    int left = 0;            // 相对于父组件
    int top = 0;             // 直接放在窗口上时，不算菜单条的高度
    int width = 0;
    int height = 0;
    std::uint32_t parent = 0;             // 0 表示直接放在窗口上
    std::vector<std::uint32_t> children;  // 选择夹用 0 隔开各个子夹，末尾有没有 0 都可能
    std::string cursor;
    std::string tag;
    int tab_index = 0;
    std::string data;

    // 菜单
    std::uint32_t hot_key = 0;
    int level = 0;
    std::string title;

    bool is_menu() const { return type == kMenuType; }
};

// 格式和上面说的不同时返回 false。
bool Parse(std::string_view record, Item& item);

// 组装成记录，活动组件指针总是写 0。original 是它原来的内容，保留字节照抄；新建的传空。
std::string Build(const Item& item, std::string_view original);

// 把活动组件指针换成 0 以后的记录。设计器开着、关着时只有它不同，所以比较和算哈希都用这个。
std::string WithoutLive(std::string_view record);

// child 在选择夹的第几个子夹里，从 0 数起。不在里面返回 -1。
int TabOf(const Item& tab_control, std::uint32_t child);

}  // namespace form_format
