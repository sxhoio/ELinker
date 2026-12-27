#include "compile_job.h"

#include <windows.h>

#include <condition_variable>
#include <exception>
#include <utility>

#include "arguments.h"
#include "instances.h"
#include "main_thread.h"
#include "mcp.h"

using nlohmann::json;
using Clock = std::chrono::steady_clock;

struct CompileJobs::Job {
    explicit Job(const json& project_path)
        // 进程号加开机以来的毫秒数：换了 IDE 或者重新启动服务以后，旧编号不会对上别的编译。
        // 编号只在编译还没做完时给出去，所以两次编译不会用到同一个时刻。
        : id(std::to_string(GetCurrentProcessId()) + "-" + std::to_string(GetTickCount64())), project_path(project_path) {}

    std::string Elapsed() const {
        const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(Clock::now() - begin).count();
        return "已经进行了 " + std::to_string(seconds) + " 秒";
    }

    const std::string id;
    const json project_path;
    const Clock::time_point begin = Clock::now();

    std::mutex mutex;  // 保护以下成员
    std::condition_variable changed;
    const RequestScope* request = nullptr;  // 发起编译的请求。它在请求线程的栈上，那个线程离开前会清空
    bool done = false;
    bool collected = false;  // 结果已经交给一个请求
    json content;
    std::exception_ptr error;
};

CompileJobs::~CompileJobs() {
    if (thread_.joinable()) {
        thread_.join();
    }
}

void CompileJobs::RequireIdleLocked() const {
    if (!latest_) {
        return;
    }
    const std::lock_guard lock(latest_->mutex);
    if (!latest_->done && pending_) {
        throw ToolError("上一次启动还在编译，" + latest_->Elapsed() + "，这次没有执行。调用 debug 的 read 等它完成。");
    }
    if (!latest_->done) {
        throw ToolError("IDE 正在编译，" + latest_->Elapsed() + "，这次没有执行。要取那次编译的结果，调用 compile，只给 compile_id：" +
                        latest_->id + "。要重新编译，等它完成后再试。");
    }
}

void CompileJobs::RequireIdle() {
    const std::lock_guard lock(mutex_);
    RequireIdleLocked();
}

json CompileJobs::Start(const json& project_path, Work work) {
    const auto job = std::make_shared<Job>(project_path);
    // 编译线程要通过请求线程栈上的 RequestScope 确认对方还在等。无论怎样离开这个函数，都先让它不能再用。
    struct Attached {
        explicit Attached(Job& job) : job(job) { job.request = RequestScope::current(); }
        ~Attached() {
            const std::lock_guard lock(job.mutex);
            job.request = nullptr;
        }
        Job& job;
    } const attached(*job);
    {
        const std::lock_guard lock(mutex_);
        RequireIdleLocked();
        if (thread_.joinable()) {
            thread_.join();  // 上一次已经做完，马上就会结束
        }
        thread_ = std::thread([job, work = std::move(work), expected = RequestScope::expected()] {
            Run(*job, work, expected);
        });
        latest_ = job;
    }
    return Wait(*job, wait_);
}

void CompileJobs::Run(Job& job, const Work& work, const std::function<void()>& expected) {
    // 会在主线程动手之前调用。请求已经返回的，AI 拿到了编号，会回来取，不算断开。
    const auto wanted = [&job] {
        const std::lock_guard lock(job.mutex);
        return !job.request || job.request->wanted();
    };
    json content;
    std::exception_ptr error;
    try {
        const RequestScope scope(wanted);
        RequestScope::Expect(expected);
        const instances::CompilingMark mark;
        content = work();
    } catch (...) {
        error = std::current_exception();  // 不能让异常离开线程，否则整个 IDE 会退出
    }
    const std::lock_guard lock(job.mutex);
    job.content = std::move(content);
    job.error = std::move(error);
    job.done = true;
    job.changed.notify_all();
}

json CompileJobs::Collect(const std::string& id) {
    std::shared_ptr<Job> job;
    {
        const std::lock_guard lock(mutex_);
        job = latest_;
    }
    if (!job || job->id != id) {
        throw ToolError("没有这个 compile_id 的编译结果。只保留最近一次的，开始新的编译、重新启动易语言或者重新允许 AI 工具连接以后就没有了。"
                        "请核对编号；还需要结果时，用 output_path 重新编译。");
    }
    return Wait(*job, wait_);
}

std::optional<json> CompileJobs::CollectLatest(std::chrono::milliseconds wait) {
    std::shared_ptr<Job> job;
    {
        const std::lock_guard lock(mutex_);
        job = latest_;
    }
    if (!job) {
        return std::nullopt;
    }
    {
        const std::lock_guard lock(job->mutex);
        if (job->collected) {
            return std::nullopt;
        }
    }
    return Wait(*job, wait);
}

json CompileJobs::Wait(Job& job, std::chrono::milliseconds wait) const {
    std::unique_lock lock(job.mutex);
    if (job.changed.wait_for(lock, wait, [&] { return job.done; })) {
        job.collected = true;
        if (job.error) {
            std::rethrow_exception(job.error);
        }
        return job.content;
    }
    if (pending_) {
        return pending_(job.Elapsed());
    }
    return JsonObject({{"running", true},
                       {"compile_id", job.id},
                       {"project_path", job.project_path},
                       {"note", "还在编译，" + job.Elapsed() + "，还不知道能不能成功。可以先处理别的工程，之后再次调用 compile，"
                                "只给这个 compile_id，就能取到结果。这个工程在编译完成前不能读写。"}});
}
