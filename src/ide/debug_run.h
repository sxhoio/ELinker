#pragma once

#include <windows.h>

#include <chrono>
#include <memory>
#include <optional>
#include <string>

#include "debug_output.h"

// IDE 的调试运行：看状态，记下程序的输出，停止。启动要接管编译，见 compile/compile.h 的 StartDebug。
// 都要在 project::Enable() 成功以后才能用。除了特别说明的，可以在任何线程调用。
//
// 钩子第一次用到时才挂，挂上就不取消，以后用户自己按 F5 的运行也会记录。钩子里只复制文字，不等任何东西：
// IDE 的调试线程要等主线程才能写输出窗口，等来等去会死锁。
namespace debug_run {

enum class State { kNotRunning, kRunning, kPaused };  // kPaused：停在断点或者“暂停 ()”
State GetState();

// 开始记录。正在运行时先只挂“运行结束”，这次运行的输出取不到，等它结束再挂其余的。
// 内部入口和预期不同时抛 project::Error，只影响调试运行。只能在主线程调用，已经在记录时什么都不做。
void Watch();
bool watching();

// 现在能不能启动，不能就抛 project::Error。只能在主线程调用，后面要紧接着启动。
void CheckStartable();

// 让程序停下来，马上返回，停好没有看 WaitEnd。没有在运行时什么都不做。只能在主线程调用。
void Stop();

// 等待可以被取消：服务停止时主线程要等请求线程结束，不能让它们继续等。
struct Waiter {
    bool cancelled = false;  // 由内部的锁保护，用 Cancel 设置
};
void Cancel(Waiter& waiter);
// 等到程序结束，返回有没有结束。
bool WaitEnd(const Waiter& waiter, std::chrono::milliseconds limit);
// 等到 cursor 后面有输出，或者程序结束。
void WaitOutput(const Waiter& waiter, const std::string& cursor, std::chrono::milliseconds limit);

// 最近一次运行的输出，见 DebugOutput。
std::optional<DebugOutput::Part> Read(const std::optional<std::string>& cursor);
std::string StartCursor();
std::string EndCursor();

// 最近一次运行的情况。
struct Run {
    bool missed = false;             // 开始记录时它已经在运行，输出取不到
    bool stopped = false;            // 是用 Stop 停下来的
    std::shared_ptr<void> process;   // 程序的进程句柄，没有取到时为空
};
Run LastRun();
// 正在被调试的进程号，没有时为 0。
DWORD ProcessId();

}  // namespace debug_run
