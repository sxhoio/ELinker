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
#include <utility>
#include <vector>

#include "function_ref.h"

// 主线程在限定时间内没有执行任务，任务已作废。
struct MainThreadBusy : std::exception {};
// 服务正在停止，任务已作废。
struct MainThreadStopped : std::exception {};

// 正在处理的请求，和处理它的线程绑定。每一步等主线程都有期限，但一次写入有很多步，机器很忙时加起来
// 可以超过一分钟。对方早就放弃了，这时再写进去，AI 会以为没写成。所以动手之前最后确认一次对方还在等。
class RequestScope {
public:
    // 一次请求里，IDE 短暂忙时总共最多等多久。
    static constexpr std::chrono::milliseconds kBriefWait{2000};

    // connected 报告对方还连着没有，会在主线程调用，要很快返回。limit 是从现在起最晚多久可以动手。
    explicit RequestScope(FunctionRef<bool()> connected, std::chrono::milliseconds limit = std::chrono::seconds(30))
        : connected_(connected), deadline_(std::chrono::steady_clock::now() + limit) {
        current_ = this;
    }
    ~RequestScope() { current_ = nullptr; }
    RequestScope(const RequestScope&) = delete;
    RequestScope& operator=(const RequestScope&) = delete;

    // 当前线程的下一次 MainThread::Call 要动手了：轮到它时先确认，对方不等了就作废，抛 MainThreadBusy。
    // 只管下一次，写完以后的 Call 不受影响。当前线程不是在处理请求时什么都不做。
    static void ConfirmNextCall() {
        if (current_) {
            current_->confirm_ = true;
        }
    }

    // 当前线程的请求只能在这个条件下执行：不符合时 check 抛出异常，说明原因。它在主线程上调用，紧接着就执行任务，
    // 所以中间不会再变。动手之前的每一次 Call 都检查，动手以后不再检查。check 要很快返回；空的表示没有条件。
    static void Expect(std::function<void()> check) {
        if (current_) {
            current_->expected_ = std::move(check);
        }
    }
    // 当前线程的请求的条件，没有时为空。
    static std::function<void()> expected() { return current_ ? current_->expected_ : nullptr; }

    // 当前线程正在处理的请求，没有时为空。它在处理请求的线程的栈上，交给别的线程用时，要保证那个线程还没离开。
    static const RequestScope* current() { return current_; }
    // 对方还在等，也没有拖得太久。
    bool wanted() const { return std::chrono::steady_clock::now() < deadline_ && connected_(); }

private:
    friend class MainThread;

    static inline thread_local RequestScope* current_ = nullptr;
    const FunctionRef<bool()> connected_;
    const std::chrono::steady_clock::time_point deadline_;
    bool confirm_ = false;
    bool acted_ = false;  // 已经有一次 Call 是动手
    std::function<void()> expected_;
    std::optional<std::chrono::milliseconds> patience_;  // 还能等多久，空表示还没等过
};

// 把工作派到 IDE 主线程执行。构造、析构、Stop 都必须在主线程调用。
//
// 任务只有两种结局：在期限内执行完；或者没开始执行就作废，以后也不会执行。
// 已经开始的任务会等它做完，所以任务可以引用调用方的局部变量，但必须很快结束。
class MainThread {
public:
    // ide_window 被禁用说明开着模态框，期间不执行任务。
    // brief_wait 是 IDE 短暂忙时一次请求总共最多等多久，只有测试会改短。
    MainThread(HWND ide_window, std::chrono::milliseconds timeout,
               std::chrono::milliseconds brief_wait = RequestScope::kBriefWait);
    ~MainThread();
    MainThread(const MainThread&) = delete;
    MainThread& operator=(const MainThread&) = delete;

    // 在其他线程调用。返回 work 的结果，work 抛出的异常原样抛出。
    // 例外：work 抛出 project::Error 而且 brief 为 true 时，说明什么都没做，在调用线程里等一会儿再执行一次，
    // 等满 brief_wait、请求方断开或者服务停止就放弃。
    template <class Work>
    auto Call(Work work) {
        std::optional<std::invoke_result_t<Work>> result;
        const auto run = [&] { result.emplace(work()); };
        Run(run);
        return std::move(*result);
    }

    // 是不是正在执行任务。任务自己处理消息时（例如编译），主线程上的其他代码会遇到这种情况。
    // 这时等待方要等任务做完，所以不能停止服务，也不能销毁本对象，否则会互相等待。只在主线程调用。
    bool running() const { return running_; }
    // 正在执行的任务结束后调用 action，之后排队的任务不再执行；传空取消。action 可以销毁本对象。只在主线程调用。
    void AfterJob(std::function<void()> action) { after_job_ = std::move(action); }

    // 作废所有还没开始的任务，并拒绝新任务。之后等待方会立即返回，不再依赖主线程。
    void Stop();
    // Stop 时调用 action，让正在等别的事情的请求也马上返回。可能调用不止一次，要很快返回。只在主线程调用。
    void OnStop(std::function<void()> action) { on_stop_.push_back(std::move(action)); }

private:
    struct Job {
        enum class State { kWaiting, kRunning, kDone, kCancelled };
        FunctionRef<void()> work;  // 指向调用方的局部变量。只有调用方还在等时才会调用
        // 这两项不为空时，执行前先核对。也属于调用方。
        const RequestScope* request = nullptr;             // 请求方还在等
        const std::function<void()>* expected = nullptr;  // 请求的条件，见 RequestScope::Expect
        State state = State::kWaiting;
        std::exception_ptr error;
    };

    void Run(FunctionRef<void()> work);
    // 排一次队。后两项的含义见 Job。
    void RunOnce(FunctionRef<void()> work, std::chrono::milliseconds timeout, const RequestScope* request,
                 const std::function<void()>* expected);
    void Wake();  // 让主线程来取任务。要先拿到 mutex_
    void RunJobs(void* const* frame);
    static LRESULT CALLBACK WindowProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam);

    const HWND ide_window_;
    const std::chrono::milliseconds timeout_;
    const std::chrono::milliseconds brief_wait_;
    HWND window_ = nullptr;
    bool running_ = false;  // 这三项只在主线程使用
    std::function<void()> after_job_;
    std::vector<std::function<void()>> on_stop_;

    std::mutex mutex_;  // 保护以下成员和所有 Job
    std::condition_variable changed_;
    std::deque<std::shared_ptr<Job>> jobs_;
    bool stopped_ = false;
    bool awake_ = false;  // 已经投了消息，主线程还没处理
    std::chrono::steady_clock::time_point posted_at_;  // 最近一次投消息的时间
};
