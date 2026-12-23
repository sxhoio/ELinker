#include "compile_tool.h"

#include <algorithm>
#include <string_view>

#include "arguments.h"
#include "compile/compile.h"
#include "ide/code_text.h"
#include "ide.h"
#include "ide/entries.h"
#include "ide/gbk.h"
#include "ide/guard.h"
#include "text.h"
#include "tool_support.h"

using nlohmann::json;

namespace {

constexpr struct {
    compile::Target target;
    const char* name;
} kTargets[] = {
    {compile::Target::kAuto, "auto"},
    {compile::Target::kWinExe, "win_exe"},
    {compile::Target::kWinConsoleExe, "win_console_exe"},
    {compile::Target::kWinDll, "win_dll"},
    {compile::Target::kEcom, "ecom"},
};

// 警告可能很多，diagnostics 里最多放这么多条，总数另给；原文都在 output 里。
constexpr int kMaxWarnings = 50;

// ---------------------------------------------------------------- 编辑器行号 → read_page 行号

std::string FormatRows(entries::PageView& page, int first, int last) {
    entries::Buffer buffer;
    entries::InitBuffer(&buffer);
    if (first <= last) {
        entries::FormatRows(&page, first, last, &buffer, 0);
    }
    std::string text(buffer.data, buffer.length);
    entries::FreeBuffer(&buffer);
    return text;
}

// 编辑器对象和 PageView 开头的字段相同。
compile::Host::Line ReadEditorLine(entries::PageView page, int row) {
    compile::Host::Line line;
    const auto type = static_cast<project::PageType>(page.type);
    if (type == project::PageType::kForm) {
        // 窗口的名称在 +0x0C。它是设计界面，没有文本。
        line.page = GbkToUtf8(*reinterpret_cast<const char* const*>(static_cast<const std::byte*>(page.form) + 0x0C));
        return line;
    }
    line.page = type == project::PageType::kCode ? GbkToUtf8(*static_cast<const char* const*>(page.assembly))
                                                 : project::FixedPageName(type);
    const int count = entries::GetRowCount(&page);
    if (row < 0 || row >= count) {
        return line;
    }
    const std::string all = FormatRows(page, 0, count - 1);
    line.text = code_text::ShowMaskedSwitch(GbkToUtf8(all));  // 和 read_page 的写法一致
    std::erase(line.text, '\r');
    // 两种行不是一一对应：表头和名称共用一行文本，子程序之间的空行、流程结束语句不占编辑器的行。
    // 所以转出开头到这一行为止的文本，这一行就在末尾，后面最多还有自动补上的流程结束语句。
    // 它前面的内容必须和整页的开头完全相同，否则对不上，不猜。
    const std::string own = FormatRows(page, row, row);
    const std::string head = FormatRows(page, 0, row);
    const std::size_t at = own.empty() ? std::string::npos : head.rfind(own);
    if (at != std::string::npos && (at == 0 || head[at - 1] == '\n') &&
        all.compare(0, at + own.size(), head, 0, at + own.size()) == 0) {
        line.number = 1 + static_cast<int>(std::ranges::count(std::string_view(head).substr(0, at), '\n'));
    }
    return line;
}

compile::Host::Line Locate(const void* editor, int row) {
    compile::Host::Line line;
    const DWORD code = guard::Run([&] { line = ReadEditorLine(*static_cast<const entries::PageView*>(editor), row); });
    return code == 0 ? line : compile::Host::Line{};
}

// ---------------------------------------------------------------- 工具

const char* TargetName(compile::Target target) {
    return std::ranges::find(kTargets, target, [](const auto& each) { return each.target; })->name;
}

compile::Request MakeRequest(const json& arguments) {
    compile::Request request;
    request.output_path = FromUtf8(arguments.at("output_path").get<std::string>());
    const std::string target = arguments.value("target", "auto");
    request.target =
        std::ranges::find_if(kTargets, [&](const auto& each) { return each.name == target; })->target;
    if (arguments.contains("static")) {
        request.static_link = arguments["static"].get<bool>();
    }
    return request;
}

json ToJson(const compile::Result& result) {
    const bool started = result.target != compile::Target::kAuto;
    json diagnostics = json::array();
    int warnings = 0;
    for (const compile::Diagnostic& each : result.diagnostics) {
        if (each.warning && ++warnings > kMaxWarnings) {
            continue;
        }
        json line, first_line, text;
        if (each.line) {
            line = *each.line;
            first_line = each.first_line;
            std::string joined;
            for (std::size_t i = 0; i < each.context.size(); ++i) {
                joined += (i ? "\n" : "") + each.context[i];
            }
            text = std::move(joined);
        }
        diagnostics.push_back(JsonObject({{"severity", each.warning ? "warning" : "error"},
                                          {"message", each.message},
                                          {"page", OrNull(each.page)},
                                          {"line", std::move(line)},
                                          {"first_line", std::move(first_line)},
                                          {"text", std::move(text)}}));
    }
    json prompts = json::array();
    for (const compile::Prompt& prompt : result.prompts) {
        prompts.push_back(JsonObject({{"text", prompt.text}, {"answer", prompt.answer}}));
    }
    json error, target, static_link, size;
    if (result.ok) {
        size = result.size;
    } else {
        error = Sentence(result.error);
    }
    if (started) {
        target = TargetName(result.target);
        if (result.target != compile::Target::kEcom) {
            static_link = result.static_link;
        }
    }
    return JsonObject({{"ok", result.ok},
                       {"error", std::move(error)},
                       {"output_path", OrNull(ToUtf8(result.output_path))},
                       {"target", std::move(target)},
                       {"static", std::move(static_link)},
                       {"size", std::move(size)},
                       {"output", result.output},
                       {"prompts", std::move(prompts)},
                       {"diagnostics", std::move(diagnostics)},
                       {"warning_count", warnings}});
}

}  // namespace

Tool MakeCompileTool(MainThread& main_thread) {
    const compile::Host host = {
        .on_main_thread =
            [&main_thread](const std::function<void()>& work) {
                try {
                    main_thread.Call([&] { return work(), true; });
                } catch (const MainThreadBusy&) {
                    throw ToolError(kMainThreadBusy);
                } catch (const MainThreadStopped&) {
                    throw ToolError(kServiceStopping);
                }
            },
        .run_function = ide::RunFunction,
        .locate = Locate,
    };
    const HWND ide_window = ide::MainWindow();
    return {
        "compile", "编译工程",
        "编译 IDE 里当前的工程，包括还没保存的修改；只编译，不运行，也不保存工程。做完才返回，大工程可能要几分钟，"
        "期间 IDE 没有响应，其他工具会返回“正在编译”。只有确实生成了新文件，ok 才为 true；失败时 output_path 原有的文件不受影响。"
        "diagnostics 是错误和警告（severity 为 error 或 warning，错误在前），以及页面、行号（和 read_page 一致，不能确定时为 null，警告都是 null）；"
        "警告不影响 ok，最多列 50 条，总数是 warning_count。output 是 IDE 输出的原文；"
        "prompts 是编译期间 IDE 弹出的提示和 ELinker 代为做出的选择。"
        "没有被调用的子程序也会参与编译检查，不需要为了检查而添加调用。"
        "代码有错时，IDE 会像用户自己编译一样打开出错的页面，光标停在出错的位置。"
        "可以用 target 编译成和工程自身不同的类型，只影响这一次，不改工程设置。"
        "易模块工程默认编译出 .ec；要试运行，就用 win_console_exe 编译成控制台程序，它从 _启动子程序 开始执行。",
        [&main_thread, host, ide_window](int, const json& arguments) {
            RequireNotCompiling();
            RequireSupportedIde();
            RequireNoDialog(ide_window);
            const json project_path = Explain([&] { return ProjectPathOf(main_thread); });
            const compile::Result result = compile::Run(MakeRequest(arguments), host);
            json content = ToJson(result);
            content["project_path"] = project_path;
            if (!result.ok) {
                throw ToolError(result.error, std::move(content));
            }
            return content;
        },
        ParseJson(R"({"additionalProperties":false,"required":["output_path"],"type":"object","properties":{
          "output_path":{"description":"输出文件的完整路径，所在目录必须已经存在。没有扩展名时按类型补上","type":"string"},
          "static":{"description":"是否静态编译，默认 true。静态编译的程序不依赖支持库文件，但编译更慢。易模块没有静态编译，不要给出","type":"boolean"},
          "target":{"description":"编译成什么：auto 是工程自身的类型，默认；win_exe 窗口程序；win_console_exe 控制台程序；win_dll 动态库，至少要有一个公开的子程序；ecom 易模块，只用于易模块工程。没有 _启动子程序 的窗口工程只能编译成 win_exe","enum":["auto","win_exe","win_console_exe","win_dll","ecom"],"type":"string"}}})"),
        false,
    };
}
