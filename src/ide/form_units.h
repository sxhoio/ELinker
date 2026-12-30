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

// 扩展界面支持库的组件：一个窗口上最先创建的那个销毁时，会把那个窗口也销毁。第一次问到一种组件时试一下，以后记住。
bool OwnsParent(std::uint32_t type);

// 扩展界面的“窗口EX”：设计器里它铺满整个窗口，不管记录里的位置和大小。
bool CoversWindow(std::uint32_t type);

// 活动组件还在不在。支持库可能自己关掉了它的窗口，对象随后就释放了，记录里的指针还是原来的。
bool IsAlive(HUNIT unit);

// 支持库会问 IDE 某个窗口是不是易语言的组件（NAS_IS_EWIN），IDE 只认工程记录里的活动组件。选择夹EX 给出数据时逐个问里面的
// 组件，不是的就不写进子夹归属。所以把临时组件摆成上下级之前要调用它，让 IDE 也认它们。做不到时返回 false。
bool RecognizeHosted();

// 用来临时创建组件的看不见的窗口，第一次用到时才建。组件都是它的子窗口。
//
// 销毁时要按创建的相反顺序逐个销毁组件，最后才是父窗口。直接销毁父窗口，或者按创建的顺序销毁，扩展界面支持库
// 会读写已经释放的内存，组件多时会崩溃，而且是在窗口过程里崩溃，guard::Run 拦不住。
class Host {
public:
    Host() = default;
    ~Host();
    Host(const Host&) = delete;
    Host& operator=(const Host&) = delete;

    // data 为空时得到默认的组件。失败返回 0。
    //
    // id 是组件编号，一般不要给：这时每次用一个工程里没有的。有的支持库按窗口和组件的编号记着它创建过的组件，再用同样的编号创建，
    // 就当成 IDE 在重新创建那一个，会关掉原来的窗口。例如“扩展界面支持库一”，用真的编号创建临时组件，设计器里的那个就没了，
    // IDE 接着刷新设计器时崩溃。窗口编号要给真的：核心库按它找“数据源”指的组件。
    // 设计器没有开着那个窗口时不能找，Create 会自己换成 0。
    HUNIT Create(const LIB_DATA_TYPE_INFO& type, std::string_view data, std::uint32_t form, int width, int height,
                 std::uint32_t id = 0);
    // 照设计器打开窗口时的做法，把 Create 创建的组件摆成上下级：先都创建好，再 Nest，最后按创建的先后各 Settle 一次。
    // 支持库这时才认上下级，例如选择夹EX 找出里面的组件各属于哪个子夹，之后两边给出的数据里都有。
    static void Nest(HUNIT unit, HUNIT container);
    static void Settle(HUNIT unit);
    // 销毁最后创建的那个，返回这个窗口是不是也没了。
    bool DestroysWindow();

private:
    HWND window_ = nullptr;
    std::vector<HWND> made_;  // 创建的先后
    UINT next_id_ = 1000;
};

}  // namespace project::units
