#include "background.h"

#include <exception>

#include "app_data.h"
#include "text.h"

void Background::Post(std::function<void()> work) {
    const std::lock_guard lock(mutex_);
    if (!active_) {
        if (thread_.joinable()) {
            thread_.join();  // 上一个线程已经做完，马上就会结束
        }
        thread_ = std::thread([this] { Run(); });  // 建不了线程时抛出异常，什么都没有改。它要等这里放开锁才取工作
        active_ = true;
    }
    queue_.push_back(std::move(work));
}

void Background::Wait() {
    if (thread_.joinable()) {
        thread_.join();
    }
}

void Background::Run() {
    std::unique_lock lock(mutex_);
    while (!queue_.empty()) {
        const auto work = std::move(queue_.front());
        queue_.pop_front();
        lock.unlock();
        try {
            work();
        } catch (const std::exception& error) {
            Log(L"后台工作出错：" + FromUtf8(error.what()));
        }
        lock.lock();
    }
    active_ = false;
}
