#include "compile/compile.h"

#include <algorithm>
#include <chrono>
#include <exception>
#include <mutex>
#include <optional>
#include <utility>

#include "compile/diagnostics.h"
#include "compile/error.h"
#include "compile/ide_run.h"
#include "compile/output_file.h"
#include "ide/debug_run.h"
#include "ide/gbk.h"
#include "ide/project.h"
#include "main_thread.h"
#include "text.h"

namespace compile {
namespace {

using Clock = std::chrono::steady_clock;

std::mutex g_mutex;  // 保护以下两项
bool g_running = false;
Clock::time_point g_begin;

// 独占编译的资格。
class Turn {
public:
    Turn() {
        const std::lock_guard lock(g_mutex);
        taken_ = !std::exchange(g_running, true);
        if (taken_) {
            g_begin = Clock::now();
        }
    }
    ~Turn() {
        if (taken_) {
            const std::lock_guard lock(g_mutex);
            g_running = false;
        }
    }
    Turn(const Turn&) = delete;
    Turn& operator=(const Turn&) = delete;
    bool taken() const { return taken_; }

private:
    bool taken_;
};

// IDE 成功写完文件后才会输出“写出可执行文件"路径"成功”（易模块是“写出易模块文件…”）。
// 只看文件不够：写完程序再写图标和版本信息时出错，留下的文件看起来也是好的。
bool ReportsSuccess(const std::string& output, const std::string& path) {
    return output.find('"' + path + '"' + ToGbk(L"成功")) != std::string::npos;
}

// 第一条错误，只有警告时为空。
const Diagnostic* FirstError(const Result& result) {
    const auto found = std::ranges::find(result.diagnostics, false, &Diagnostic::warning);
    return found == result.diagnostics.end() ? nullptr : &*found;
}

// 去掉末尾的空白，转成 UTF-8。
std::vector<Prompt> ShownPrompts(const std::vector<Prompt>& prompts) {
    std::vector<Prompt> shown;
    for (const Prompt& prompt : prompts) {
        const std::size_t end = prompt.text.find_last_not_of("\r\n ") + 1;  // 全是空白时为 0
        shown.push_back({GbkToUtf8(prompt.text.substr(0, end)), prompt.answer});
    }
    return shown;
}

std::string FailureReason(const Result& result) {
    if (const Diagnostic* error = FirstError(result)) {
        return "编译失败：" + error->message;
    }
    if (!result.prompts.empty()) {
        return "编译没有完成。IDE 提示：“" + result.prompts.back().text + "”";
    }
    return "编译失败，原因见 IDE 的输出";
}

void Compile(const Request& request, const Host& host, Result& result) {
    std::optional<OutputFile> file;
    IdeOutcome outcome;
    std::exception_ptr error;
    RequestScope::ConfirmNextCall();  // 编译会占住 IDE 很久，还会覆盖输出文件，没人等就不要开始
    const auto work = [&] {
        const Clock::time_point begin = Clock::now();
        try {
            const Target own = ProjectTarget();
            const Target target = request.target == Target::kAuto ? own : request.target;
            if (target == Target::kEcom && own != Target::kEcom) {
                throw Error("当前工程不是易模块，不能编译成 .ec。确实需要时，请让用户先在 IDE 的工程配置里改成易模块");
            }
            const bool static_link = request.static_link.value_or(target != Target::kEcom);
            file.emplace(request.output_path, target);
            outcome = CompileInIde(file->temporary_path(), target, static_link, host);
            result.target = target;
            result.static_link = static_link;
        } catch (const project::Error& busy) {
            if (busy.brief) {
                throw;  // 还没有开始编译，MainThread 过一会儿再试
            }
            error = std::current_exception();
        } catch (...) {
            error = std::current_exception();  // 不能让异常穿过 IDE 的消息循环
        }
        result.main_thread_ms = static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - begin).count());
    };
    try {
        host.on_main_thread(work);
    } catch (const project::Error& busy) {
        throw Error(busy.what());  // 一直没等到
    }
    if (error) {
        std::rethrow_exception(error);
    }

    result.output_path = file->path();
    result.output = GbkToUtf8(outcome.output);
    const std::string temporary = GbkToUtf8(file->temporary_path());
    for (std::size_t at = 0; (at = result.output.find(temporary, at)) != std::string::npos;) {
        result.output.replace(at, temporary.size(), ToUtf8(file->path()));  // 临时文件的路径对调用者没有意义
    }
    result.prompts = ShownPrompts(outcome.prompts);
    result.diagnostics = ParseDiagnostics(result.output, outcome.jump);
    if (!outcome.crash.empty()) {
        throw Error(outcome.crash);
    }
    // 易模块写好之后，IDE 还可能按用户的设置自动签名，签名失败时“写出…成功”已经输出过了。
    const bool sign_failed = result.target == Target::kEcom && FirstError(result) != nullptr;
    if (sign_failed || !ReportsSuccess(outcome.output, file->temporary_path())) {
        throw Error(FailureReason(result));
    }
    if (outcome.uncertain) {
        throw Error("编译中出现了 ELinker 不认识的提示框，已替用户取消，没有使用编译结果。提示框内容：" +
                    result.prompts.back().text);
    }
    result.size = file->Commit();
    result.ok = true;
}

}  // namespace

std::string Busy() {
    const std::lock_guard lock(g_mutex);
    if (!g_running) {
        return {};
    }
    const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(Clock::now() - g_begin).count();
    return "IDE 正在编译，已经进行了 " + std::to_string(seconds) + " 秒，请等它完成后再试";
}

Result Run(const Request& request, const Host& host) {
    Result result;
    const Turn turn;
    if (!turn.taken()) {
        result.error = Busy();
        return result;
    }
    try {
        Compile(request, host, result);
    } catch (const std::exception& error) {
        result.error = error.what();
    }
    return result;
}

Started StartDebug(const Host& host) {
    const Turn turn;
    if (!turn.taken()) {
        throw Error(Busy());
    }
    IdeOutcome outcome;
    Started started;
    std::exception_ptr error;
    RequestScope::ConfirmNextCall();  // 会真的执行程序，没人等就不要开始
    host.on_main_thread([&] {
        try {
            outcome = RunInIde(host);
            // 程序就算马上退出，也要等主线程处理了消息才会清掉状态，所以这时看得准。
            started.ok = debug_run::GetState() != debug_run::State::kNotRunning;
        } catch (const project::Error& busy) {
            if (busy.brief) {
                throw;  // 什么都还没做，MainThread 过一会儿再试
            }
            error = std::current_exception();
        } catch (...) {
            error = std::current_exception();  // 不能让异常穿过 IDE 的消息循环
        }
    });
    if (error) {
        std::rethrow_exception(error);
    }
    if (!outcome.crash.empty()) {
        throw Error(outcome.crash);
    }
    Result result;
    result.output = GbkToUtf8(outcome.output);
    result.prompts = ShownPrompts(outcome.prompts);
    result.diagnostics = ParseDiagnostics(result.output, outcome.jump);
    if (!started.ok) {
        started.error = FailureReason(result);
        constexpr std::size_t kShown = 2000;
        if (result.diagnostics.empty() && result.prompts.empty() && !result.output.empty() && result.output.size() <= kShown) {
            started.error += "：" + result.output;
        }
    }
    started.prompts = std::move(result.prompts);
    started.diagnostics = std::move(result.diagnostics);
    return started;
}

}  // namespace compile
