#pragma once

#include <string>
#include <vector>

#include "main_thread.h"

// 查当前能用的命令：支持库的命令、对象方法、数据类型、常量，以及已引用模块的公开子程序、类方法、数据类型、
// DLL 命令、常量和全局变量（IDE 导入模块时只带进公开的这些）。
//
// 直接读 IDE 已经加载的支持库信息和工程对象，每次现查，不建索引，不重新加载支持库。
// 支持库信息是只读的静态数据，在工作线程遍历；主线程只用来取支持库列表、查模块的内容。
namespace commands {

struct Argument {
    std::string name;
    std::string type;
    std::string explain;
    std::string default_value;  // 省略时用的值，没有说明时为空
    bool optional = false;      // 可以省略
    bool by_reference = false;  // 要传变量，命令会改写它
    bool array = false;         // 要传整个数组
};

// 数据类型的成员、属性、方法，或枚举的取值。
struct Member {
    std::string name;
    std::string type;     // 方法和事件为空；枚举是取值。模块数据类型的数组成员，维数写在名称后面
    std::string explain{};  // 只有模块数据类型的成员有
};

struct Command {
    enum class Kind { kCommand, kMethod, kDataType, kConstant, kModuleSub, kModuleMethod, kDllCommand, kGlobalVar };
    Kind kind = Kind::kCommand;
    std::string name;     // 方法写成“类型.方法”，类型是数据类型名，写代码时换成变量名；常量带开头的 #
    std::string library;  // 支持库名称；模块里的是“模块 模块名”
    std::string explain;
    // 命令、方法、子程序
    std::vector<Argument> arguments;
    bool repeat_last = false;  // 最后一个参数可以重复多次
    std::string return_type;   // 没有返回值时为空，返回数组时以“[]”结尾；全局变量是它的类型
    // 数据类型
    std::vector<Member> members;
    std::vector<std::string> properties;
    std::vector<std::string> methods;
    std::vector<std::string> events;
    // 常量：文本带引号。模块的长文本只有长度和开头，图片和声音只有大小
    std::string value;
    bool text_value = false;   // 只有 ListModule：value 是文本常量的全文，不带引号
    std::string library_file;  // 模块的 DLL 命令：库文件名和库中的命令名
    std::string entry;
};

struct Query {
    std::string text;     // 几个词用空格隔开，要全部命中。可以写“类型.方法”
    std::string library;  // 只查名称或文件名里含有它的支持库，空串表示全部；“模块”或模块名只查模块
    int limit = 20;
};

struct Result {
    std::vector<Command> found;  // 名称完全相同的在最前，然后是名称包含、名称里依次含有各个字、说明里提到的
    int total = 0;
    std::vector<std::string> unreadable;  // 信息不规范、没能查完的支持库
};

// 支持库里一个数据类型的事件名称（UTF-8），隐藏的不算。events 是 count 个 EVENT_INFO 或 EVENT_INFO2 组成的数组，
// 两种大小不同，按每项的 EV_IS_VER2 标志区分。
std::vector<std::string> EventNames(const void* events, int count);

// 一个模块带进工程的全部公开内容。
struct ModuleContents {
    std::vector<Command> items;        // 按工程里的先后，文本常量给全文
    std::vector<std::string> classes;  // 类名，包括没有公开方法的
    int unreadable = 0;                // 读不出来的项数
};
// index 是 modules::ListModules 里的下标。只能在 IDE 主线程调用，出错抛 project::Error。
ModuleContents ListModule(int index);

// 在工作线程调用，不能在 IDE 主线程调用。要先 project::Enable()。没有打开工程时只查支持库。
// 参数不对抛 Workspace::Problem；IDE 正忙抛 project::Error(kBusy)；MainThread 的异常原样抛出。
Result Search(MainThread& main_thread, const Query& query);

}  // namespace commands
