#pragma once

// 挂住 IDE“往输出窗口写一行”的函数。编译时要取 IDE 的输出，调试运行时要取程序的输出，同一个入口只挂一次。
// 除了钩子自己，都只能在主线程用。
namespace output_hook {

// 写进输出窗口以前调用，可能在任何线程。text 为空表示清空输出窗口。常驻以后才会设置。
using Watcher = void (*)(const char* text);
inline Watcher g_watcher = nullptr;

// 写完以后调用，只在主线程，只在编译期间设置。newline 非空时 IDE 保证以换行结尾。
using Listener = void (*)(const char* text, const char* newline);
inline Listener g_listener = nullptr;

// 这个函数还是不是预期的样子，别的插件挂了钩子也算是。挂上以前必须先看它；我们自己常驻以后也能看，标准不变。
bool Verify();

// 挂上和取消，要在 Detours 的事务里调用。已经常驻时两个都什么也不做。
void Attach();
void Detach();
// 事务提交成功以后调用：以后一直挂着。
void Keep();

}  // namespace output_hook
