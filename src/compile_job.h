#pragma once

#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <thread>

// 让编译在单独的线程里等主线程，请求等一会儿就可以先返回，以后凭编号来取结果。
// 线程只在编译期间存在；只保留最近一次编译的结果，直到下一次开始。
//
// 编译一定会自己结束：做完，或者 MainThread 停止后作废。所以析构时直接等线程结束，不会互相等待，
// 前提是 MainThread 已经停止或者没有在执行任务，并且比本对象活得久。
class CompileJobs {
public:
    // 做完才返回。返回工具的结果，失败时抛 ToolError。
    using Work = std::function<nlohmann::json()>;

    // 没等到结果时返回什么。elapsed 例如“已经进行了 20 秒”。
    using Pending = nlohmann::json (*)(const std::string& elapsed);

    // wait 是一次请求最多等多久。debug 启动程序也用它，这时给出 pending，不用编号，结果用 CollectLatest 取。
    explicit CompileJobs(std::chrono::milliseconds wait, Pending pending = nullptr) : wait_(wait), pending_(pending) {}
    ~CompileJobs();
    CompileJobs(const CompileJobs&) = delete;
    CompileJobs& operator=(const CompileJobs&) = delete;

    // 以下都可以在多个请求线程里同时调用。

    // 正在编译时抛 ToolError，里面写明编号，断开过的 AI 也能接着取结果。
    void RequireIdle();
    // 开始编译并等它。等到了就返回 work 的结果，或者抛出它的异常；没等到返回“还在编译”和编号。
    // 还没轮到主线程时请求方断开，编译就作废；已经开始的不受影响。
    nlohmann::json Start(const nlohmann::json& project_path, Work work);
    // 取这个编号的结果，没做完就再等一会儿。返回的内容和 Start 一样。
    nlohmann::json Collect(const std::string& id);
    // 取最近一次的结果，最多等 wait。没有，或者已经交给别的请求时返回空。
    std::optional<nlohmann::json> CollectLatest(std::chrono::milliseconds wait);

private:
    struct Job;

    static void Run(Job& job, const Work& work, const std::function<void()>& expected);
    void RequireIdleLocked() const;  // 要先拿到 mutex_
    nlohmann::json Wait(Job& job, std::chrono::milliseconds wait) const;

    const std::chrono::milliseconds wait_;
    const Pending pending_;
    std::mutex mutex_;  // 保护以下两项。编译线程不会用到它
    std::shared_ptr<Job> latest_;
    std::thread thread_;  // 做 latest_ 的线程
};
