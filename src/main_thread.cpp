#include "main_thread.h"

#include <intrin.h>

#include <algorithm>
#include <stdexcept>
#include <utility>

#include "ide/project.h"
#include "module.h"

namespace {

constexpr wchar_t kWindowClass[] = L"ELinkerMainThread";
constexpr UINT kRunJobs = WM_APP;
constexpr UINT_PTR kRetryTimer = 1;
constexpr UINT kRetryInterval = 100;  // 毫秒

}  // namespace

MainThread::MainThread(HWND ide_window, std::chrono::milliseconds timeout)
    : ide_window_(ide_window), timeout_(timeout) {
    WNDCLASSW window_class{};
    window_class.lpfnWndProc = WindowProc;
    window_class.hInstance = ThisModule();
    window_class.lpszClassName = kWindowClass;
    RegisterClassW(&window_class);
    window_ = CreateWindowW(kWindowClass, nullptr, 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, window_class.hInstance, nullptr);
    if (!window_) {
        throw std::runtime_error("cannot create the main thread window");
    }
    SetWindowLongPtrW(window_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
}

MainThread::~MainThread() {
    Stop();
    CloseHandle(stop_event_);
    DestroyWindow(window_);
    UnregisterClassW(kWindowClass, ThisModule());
}

void MainThread::Stop() {
    const std::lock_guard lock(mutex_);
    stopped_ = true;
    SetEvent(stop_event_);
    for (const auto& job : jobs_) {
        job->state = Job::State::kCancelled;
    }
    jobs_.clear();
    changed_.notify_all();
}

// 队列里最多放一条我们的消息。每个任务都投一条的话，请求多、机器忙时会积压到系统的上限（一万条），
// 用户的按键就放不进来，字会丢。
void MainThread::Wake() {
    awake_ = awake_ || PostMessageW(window_, kRunJobs, 0, 0);
}

void MainThread::Run(FunctionRef<void()> work) {
    const auto deadline = std::chrono::steady_clock::now() + timeout_;
    const auto job = std::make_shared<Job>();
    job->work = work;
    if (RequestScope* const request = RequestScope::current_; request && std::exchange(request->confirm_, false)) {
        job->request = request;
    }

    std::unique_lock lock(mutex_);
    if (stopped_) {
        throw MainThreadStopped();
    }
    jobs_.push_back(job);
    Wake();

    const auto finished = [&] { return job->state == Job::State::kDone || job->state == Job::State::kCancelled; };
    if (!changed_.wait_until(lock, deadline, finished)) {
        if (job->state == Job::State::kWaiting) {
            // 移出队列后主线程再也看不到它，不会补执行。
            std::erase(jobs_, job);
            throw MainThreadBusy();
        }
        changed_.wait(lock, finished);
    }
    if (job->state == Job::State::kCancelled) {
        throw MainThreadStopped();
    }
    if (job->error) {
        std::rethrow_exception(job->error);
    }
}

void MainThread::RunJobs(void* const* frame) {
    std::unique_lock lock(mutex_);
    awake_ = false;
    if (running_) {
        return;  // 任务自己处理了消息，不能在它中间插入另一个任务。它做完以后会再看队列
    }
    project::NoteCallStack(frame);
    running_ = true;
    // 每次只做一个，剩下的重新排队，让用户的输入先处理。
    if (!jobs_.empty() && !IsWindowEnabled(ide_window_)) {
        // 模态框自己也在处理消息，所以会走到这里。留在队列里，过一会儿再看，直到等待方放弃。
        SetTimer(window_, kRetryTimer, kRetryInterval, nullptr);
    } else if (!jobs_.empty() && !after_job_) {
        const auto job = jobs_.front();
        jobs_.pop_front();
        job->state = Job::State::kRunning;
        lock.unlock();
        try {
            if (job->request && !job->request->wanted()) {
                throw MainThreadBusy();
            }
            job->work();
        } catch (...) {
            job->error = std::current_exception();
        }
        lock.lock();
        job->state = Job::State::kDone;
        changed_.notify_all();
        if (!jobs_.empty()) {
            Wake();
        }
    }
    running_ = false;
    lock.unlock();
    if (const auto action = std::exchange(after_job_, nullptr)) {
        action();  // 本对象可能已经销毁，后面不能再访问成员
    }
}

#pragma optimize("y", off)  // 要有标准栈帧，才能从这里往外找调用者
LRESULT CALLBACK MainThread::WindowProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    if (message == kRunJobs || message == WM_TIMER) {
        KillTimer(window, kRetryTimer);
        reinterpret_cast<MainThread*>(GetWindowLongPtrW(window, GWLP_USERDATA))
            ->RunJobs(static_cast<void* const*>(_AddressOfReturnAddress()) - 1);
        return 0;
    }
    return DefWindowProcW(window, message, wparam, lparam);
}
#pragma optimize("", on)
