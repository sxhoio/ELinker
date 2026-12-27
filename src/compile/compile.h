#pragma once

#include <windows.h>

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

// 让正在运行的 IDE 编译当前工程。只编译，不运行，也不保存工程。
//
// 怎么调用：
//   1. 启动时先成功调用一次 project::Enable()。
//   2. 准备一个 Host，在工作线程调用 Run，做完才返回。Run 自己把需要的部分派到主线程。
//   3. 其他要用主线程的工具，先看 Busy()：不为空就直接把它返回给调用者，不要排队。
//
// 等待和超时：
//   - 编译在 IDE 主线程上同步执行，中途不能取消。小工程普通编译约 0.1 秒，静态编译约 2 秒，大工程可能要几分钟；
//     这段时间 IDE 没有响应，和用户自己编译时一样。
//   - on_main_thread 只应限制“等主线程开始执行”的时间，开始之后必须一直等到做完，因为 work 引用了 Run 的局部变量。
//   - 请求方断开不用特别处理：编译照常做完并清理好，只是结果没人收。不要让多个线程为同一次编译重试。
//   - 链接器一直没有输出时，满 10 分钟会终止它，返回失败。
//
// 可能返回的错误（Result::error，中文，可以直接给调用者看）：
//   - 没有开始编译：正在编译；IDE 正在忙、没有工程、正在调试、工程只读；output_path 不是完整路径、目录不存在、
//     扩展名和类型不符、含有系统代码页不能表示的字符、太长；输出文件被占用；IDE 版本不对；
//     link.ini 里的链接后动作会启动编译出的程序；不是易模块的工程要编译成 .ec；易模块要静态编译。
//   - 编译失败：第一条错误信息；或者 IDE 弹出的提示。详细内容在 output、diagnostics、prompts。
//   - 编译成功但不能用：生成的文件无效；出现过不认识的提示框；最后替换输出文件时被占用。
//   - IDE 内部出错：会建议保存工程并重启 IDE。
// 不管哪一种，output_path 原有的文件都保持原样，临时文件会删掉。
//
// 编译成和工程自身不同的类型时，只影响这一次：工程设置、“已修改”、撤销记录都不变，出错也一样。
//
// 除特别说明外，文本都是 UTF-8。
namespace compile {

enum class Target { kAuto, kWinExe, kWinConsoleExe, kWinDll, kEcom };

struct Request {
    std::wstring output_path;         // 完整路径，目录必须已经存在。没有扩展名时按类型补上
    Target target = Target::kAuto;    // kAuto 是工程自身的类型；kEcom 只用于易模块工程
    std::optional<bool> static_link;  // 不指定时静态编译；易模块没有静态编译
};

// 编译期间出现的提示框，以及替用户做的选择。
struct Prompt {
    std::string text;
    std::string answer;
};

struct Diagnostic {
    std::string message;               // IDE 输出的原文，一行
    bool warning = false;              // 警告，不影响编译是否成功
    std::string page;                  // 出错的页面，不能确定时为空
    std::optional<int> line;           // 从 1 开始，和 read_page 的行一致；不能确定时为空
    int first_line = 0;                // context 第一行的行号
    std::vector<std::string> context;  // 出错行和它的前后各两行；没有行号时为空
};

struct Result {
    bool ok = false;     // 只有输出文件确实是这次新生成的、内容有效、已经放到 output_path，才为 true
    std::string error;   // 失败的原因；成功时为空
    std::wstring output_path;
    Target target = Target::kAuto;  // 实际编译成的类型，还没开始编译就失败时为 kAuto
    bool static_link = false;
    std::uint64_t size = 0;
    std::string output;  // IDE 输出窗口里这次编译的全部内容，包括链接器的输出
    std::vector<Prompt> prompts;
    std::vector<Diagnostic> diagnostics;
    int main_thread_ms = 0;  // 占用 IDE 主线程的时间
};

// 编译器需要的外部能力，由接入的一方提供。后两个只在主线程调用。
struct Host {
    // 把 work 派到 IDE 主线程，等它做完再返回，不管要多久。派不过去时抛 std::exception，what() 会成为
    // Result::error，并保证 work 以后也不会执行。work 自己不抛异常。
    std::function<void(const std::function<void()>& work)> on_main_thread;

    // 执行 IDE 的一项官方功能（NES_RUN_FUNC），返回 IDE 有没有处理。
    std::function<bool(DWORD function, void* param1, void* param2)> run_function;

    // 编辑器里的一行对应哪个页面、read_page 的哪一行。row 是编辑器自己的行号，从 0 开始。
    // 两种行号不是一一对应的，换算方法。
    struct Line {
        std::string page;          // 页面名称，和 list_pages 一致
        std::optional<int> number;  // 从 1 开始；对不上时为空，不要猜
        std::string text;          // 整页文本，和 read_page 一致
    };
    std::function<Line(const void* editor, int row)> locate;
};

// 编译当前工程，做完才返回，可能要几分钟。在工作线程调用，不抛异常。
// 同一时间只编译一个，已经在编译时立即返回失败。
Result Run(const Request& request, const Host& host);

// 编译当前工程并调试运行，等同于用户按 F5，程序启动或者编译失败就返回。没有轮到、现在不能启动时抛 std::exception，
// 这时什么都没做，project::Error 和 on_main_thread 的错误原样抛出。IDE 内部出错也抛异常。用法和 Run 相同。
struct Started {
    bool ok = false;
    std::string error;                    // 没有启动的原因，启动了为空
    std::vector<Prompt> prompts;
    std::vector<Diagnostic> diagnostics;  // 启动了也可能有警告
};
Started StartDebug(const Host& host);

// 正在编译时返回一句说明，否则返回空。可以在任何线程调用，不等待。
// 编译期间主线程被占住，其他要用主线程的工具应该先看这里，直接把说明返回给调用者。
std::string Busy();

}  // namespace compile
