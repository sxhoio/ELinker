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
constexpr std::chrono::milliseconds kBriefInterval{50};  // IDE 短暂忙时，隔多久再试

}  // namespace

MainThread::MainThread(HWND ide_window, std::chrono::milliseconds timeout, std::chrono::milliseconds brief_wait)
    : ide_window_(ide_window), timeout_(timeout), brief_wait_(brief_wait) {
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
    DestroyWindow(window_);
    UnregisterClassW(kWindowClass, ThisModule());
}

void MainThread::Stop() {
    {
        const std::lock_guard lock(mutex_);
        stopped_ = true;
        for (const auto& job : jobs_) {
            job->state = Job::State::kCancelled;
        }
        jobs_.clear();
        changed_.notify_all();
    }
    for (const auto& action : on_stop_) {
        action();
    }
}

// 队列里平时最多放一条我们的消息。每个任务都投一条的话，请求多、机器忙时会积压到系统的上限（一万条），
// 用户的按键就放不进来，字会丢。
// 但那条消息万一没有送到，只投一次就再也叫不醒主线程了。所以过了半个期限还没有处理，再来请求时补投一条。
// 间隔和请求的多少无关：期限是 5 秒，主线程一直没有响应时，一分钟最多约 24 条。多收到时任务已经作废，什么都不做。
void MainThread::Wake() {
    const auto now = std::chrono::steady_clock::now();
    if ((!awake_ || now - posted_at_ >= timeout_ / 2) && PostMessageW(window_, kRunJobs, 0, 0)) {
        awake_ = true;
        posted_at_ = now;
    }
}

void MainThread::Run(FunctionRef<void()> work) {
    using Clock = std::chrono::steady_clock;
    using std::chrono::milliseconds;
    RequestScope* const request = RequestScope::current_;
    // 再试时也要确认，所以在这里取一次，每次都带上。
    const RequestScope* const confirm = request && std::exchange(request->confirm_, false) ? request : nullptr;
    const auto* const expected = request && request->expected_ && (confirm || !request->acted_) ? &request->expected_ : nullptr;
    if (confirm) {
        request->acted_ = true;
    }

    std::exception_ptr busy;
    try {
        return RunOnce(work, timeout_, confirm, expected);
    } catch (const project::Error& error) {
        if (!error.brief) {
            throw;
        }
        busy = std::current_exception();
    }

    // 期限是整个请求共用的：一次请求要访问 IDE 很多次，每次都等满的话加起来会很久。
    const Clock::time_point begin = Clock::now();
    const milliseconds patience = request ? request->patience_.value_or(brief_wait_) : brief_wait_;
    const auto left = [&] { return patience - std::chrono::duration_cast<milliseconds>(Clock::now() - begin); };
    while (left() > milliseconds::zero() && (!request || request->wanted())) {
        {
            std::unique_lock lock(mutex_);
            if (changed_.wait_for(lock, std::min(left(), kBriefInterval), [&] { return stopped_; })) {
                throw MainThreadStopped();
            }
        }
        try {
            RunOnce(work, std::clamp(left(), milliseconds(1), timeout_), confirm, expected);
            if (request) {
                request->patience_ = left();
            }
            return;
        } catch (const project::Error& error) {
            if (!error.brief) {
                throw;
            }
        } catch (const MainThreadBusy&) {
            break;  // 没有轮到，或者请求方不等了。都没有执行，原因还是前面那个
        }
    }
    if (request) {
        request->patience_ = milliseconds::zero();
    }
    std::rethrow_exception(busy);
}

void MainThread::RunOnce(FunctionRef<void()> work, std::chrono::milliseconds timeout, const RequestScope* request,
                         const std::function<void()>* expected) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    const auto job = std::make_shared<Job>();
    job->work = work;
    job->request = request;
    job->expected = expected;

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
            if (job->expected) {
                (*job->expected)();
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
