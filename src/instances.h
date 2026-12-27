#pragma once

#include <windows.h>

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

// 同时打开的几个易语言怎么互相找到。都不访问对方的主线程：对方正在编译、卡住也照样能查。
namespace instances {

// 一个端口段：第一个是共用端口，后面 19 个给每个 IDE 各用一个。
constexpr int kPortCount = 20;

// 共用端口，默认 19300。所有 IDE 都在上面等连接，AI 工具只要连它。
// 环境变量 ELINKER_FIRST_PORT 可以换成别的端口段，不同段的 IDE 互相看不到。测试用它和用户正在用的 IDE 隔开。
// 进程里第一次用到时读取，之后不变。
int SharedPort();

struct Instance {
    HWND window;  // 登记用的窗口
    DWORD process_id;
    HWND ide_window;
    int port;        // 它自己的端口，发到这里的请求一定由它处理
    bool compiling;  // 正在执行 compile。用户自己按 F7 编译的不知道
};

// 同一个端口段里正在接受连接的全部 IDE，包括自己。只看得到同一个桌面上的。
// 登记写在窗口里，进程退出、崩溃时系统会收回窗口，所以不会有过期的记录。可以在任何线程调用。
// 要么是完整的，要么系统没给出来，是空的。自己登记着却不在里面，就是没取到，不能当成没有别的 IDE。
std::vector<Instance> List();

// 它正在监听共用端口的套接字，是它那个进程里的句柄；没有或者已经退出时为 0。不为 0 时一定还没有关闭。
std::uintptr_t Listener(const Instance& instance);

// 让还没有共用端口的 IDE 都再试一次：有一份可以复制了，或者占着它的停止服务了。只投递消息，不等它们。
// 再试失败的不会通知别人，所以不会互相循环。可以在任何线程调用。
void NotifyWaiting();

// 窗口标题，窗口在自己的进程里也不发消息。可以在任何线程调用。
std::wstring WindowTitle(HWND window);

// 存在期间，自己在 List 里显示为正在编译。可以在任何线程创建。
class CompilingMark {
public:
    CompilingMark();
    ~CompilingMark();
    CompilingMark(const CompilingMark&) = delete;
    CompilingMark& operator=(const CompilingMark&) = delete;
};

// 登记自己，销毁时取消。构造和析构必须在 IDE 主线程。
class Registration {
public:
    // 有人向 window() 投递 kNotify 时，在主线程调用 on_notify。
    static constexpr UINT kNotify = WM_APP;

    Registration(HWND ide_window, std::function<void()> on_notify);
    ~Registration();
    Registration(const Registration&) = delete;
    Registration& operator=(const Registration&) = delete;

    // 自己的端口已经能连了，别的 IDE 从现在起看得到自己。可以在任何线程调用。
    void Announce(int port) const;
    // 自己在用这个套接字监听共用端口，别的 IDE 从现在起可以来复制，还没有的马上通知它们。
    // 本对象销毁以后才能关闭它。可以在任何线程调用。
    void Publish(std::uintptr_t listener) const;
    HWND window() const { return window_; }

private:
    static LRESULT CALLBACK WindowProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam);

    const std::function<void()> on_notify_;
    HWND window_ = nullptr;
};

}  // namespace instances
