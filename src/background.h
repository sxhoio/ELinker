#pragma once

#include <deque>
#include <functional>
#include <mutex>
#include <thread>

// 把写日志、选端口、算哈希这类耗时工作移出 IDE 主线程。
// 有工作时才创建线程，按顺序做完就退出，不常驻。
class Background {
public:
    ~Background() { Wait(); }

    // 系统建不了线程时抛出 std::system_error，这个工作不会再做。
    void Post(std::function<void()> work);
    // 等已经提交的工作全部做完。不能在工作里调用。
    void Wait();

private:
    void Run();

    std::mutex mutex_;
    std::deque<std::function<void()>> queue_;
    bool active_ = false;  // 线程还会不会再取工作
    std::thread thread_;   // 只由提交方和等待方操作，它们都在主线程
};
