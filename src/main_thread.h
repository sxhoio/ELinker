#pragma once

#include <windows.h>

#include <chrono>
#include <condition_variable>
#include <deque>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <type_traits>

// 主线程在限定时间内没有执行任务，任务已作废。
struct MainThreadBusy : std::exception {};
// 服务正在停止，任务已作废。
struct MainThreadStopped : std::exception {};

// 把工作派到 IDE 主线程执行。构造、析构、Stop 都必须在主线程调用。
//
// 任务只有两种结局：在期限内执行完；或者没开始执行就作废，以后也不会执行。
// 已经开始的任务会等它做完，所以任务可以引用调用方的局部变量，但必须很快结束。
class MainThread {
public:
    // ide_window 被禁用说明开着模态框，期间不执行任务。
    MainThread(HWND ide_window, std::chrono::milliseconds timeout);
    ~MainThread();
    MainThread(const MainThread&) = delete;
    MainThread& operator=(const MainThread&) = delete;

    // 在其他线程调用。返回 work 的结果，work 抛出的异常原样抛出。
    template <class Work>
    auto Call(Work work) {
        std::optional<std::invoke_result_t<Work>> result;
        Run([&] { result.emplace(work()); });
        return std::move(*result);
    }

    // 是不是正在执行任务。任务自己处理消息时（例如编译），主线程上的其他代码会遇到这种情况。
    // 这时等待方要等任务做完，所以不能停止服务，也不能销毁本对象，否则会互相等待。只在主线程调用。
    bool running() const { return running_; }
    // 正在执行的任务结束后调用 action，之后排队的任务不再执行；传空取消。action 可以销毁本对象。只在主线程调用。
    void AfterJob(std::function<void()> action) { after_job_ = std::move(action); }

    // 作废所有还没开始的任务，并拒绝新任务。之后等待方会立即返回，不再依赖主线程。
    void Stop();

private:
    struct Job {
        enum class State { kWaiting, kRunning, kDone, kCancelled };
        std::function<void()> work;
        State state = State::kWaiting;
        std::exception_ptr error;
    };

    void Run(std::function<void()> work);
    void Wake();  // 让主线程来取任务。要先拿到 mutex_
    void RunJobs(void* const* frame);
    static LRESULT CALLBACK WindowProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam);

    const HWND ide_window_;
    const std::chrono::milliseconds timeout_;
    HWND window_ = nullptr;
    bool running_ = false;  // 这两项只在主线程使用
    std::function<void()> after_job_;

    std::mutex mutex_;  // 保护以下成员和所有 Job
    std::condition_variable changed_;
    std::deque<std::shared_ptr<Job>> jobs_;
    bool stopped_ = false;
    bool awake_ = false;  // 已经投了消息，主线程还没处理
};
