#include "compile/diagnostics.h"

#include <algorithm>
#include <iterator>

namespace compile {
namespace {

std::vector<std::string_view> Lines(std::string_view text) {
    std::vector<std::string_view> lines;
    while (!text.empty()) {
        const std::size_t end = text.find('\n');
        std::string_view line = text.substr(0, end);
        if (line.ends_with('\r')) {
            line.remove_suffix(1);
        }
        lines.push_back(line);
        text.remove_prefix(end == std::string_view::npos ? text.size() : end + 1);
    }
    return lines;
}

// IDE 自己的错误写作“错误(10037): …”，它报错时会跳到出错的位置。
bool IsIdeError(std::string_view line) {
    return line.starts_with("错误(");
}

// 没有对应的源码位置的错误：链接器（link.exe）和链接插件（link.dll）的，还有编译易模块时没有设置模块名称、
// 自动签名失败，它们写作“错误：…”或“错误: …”。
bool IsOtherError(std::string_view line) {
    return line.find("error LNK") != std::string_view::npos || line.starts_with("找不到静态库") ||
           line.starts_with("找不到静态依赖文件") || line.starts_with("支持库错误：") || line.starts_with("错误：") ||
           line.starts_with("错误: ");
}

// IDE 的警告写作“!!! 警告： …”，复制易模块失败这类写作“警告: …”。
bool IsWarning(std::string_view line) {
    return line.starts_with("!!! 警告") || line.starts_with("警告:") || line.starts_with("警告：");
}

}  // namespace

std::vector<Diagnostic> ParseDiagnostics(std::string_view output, const std::optional<Host::Line>& jump) {
    std::vector<Diagnostic> diagnostics;
    std::vector<Diagnostic> warnings;  // 排在全部错误后面
    for (const std::string_view line : Lines(output)) {
        if (IsWarning(line)) {
            warnings.push_back({.message = std::string(line), .warning = true});
        } else if (IsIdeError(line) || IsOtherError(line)) {
            diagnostics.push_back({.message = std::string(line)});
        }
    }
    const auto with_warnings = [&] {
        std::ranges::move(warnings, std::back_inserter(diagnostics));
        return std::move(diagnostics);
    };
    // 只跳了一次，所以只有恰好一条 IDE 错误时才能确定位置是它的。
    const auto is_ide_error = [](const Diagnostic& each) { return IsIdeError(each.message); };
    if (!jump || std::ranges::count_if(diagnostics, is_ide_error) != 1) {
        return with_warnings();
    }
    Diagnostic& error = *std::ranges::find_if(diagnostics, is_ide_error);
    error.page = jump->page;
    error.line = jump->number;
    if (jump->number) {
        constexpr int kAround = 2;
        const std::vector<std::string_view> lines = Lines(jump->text);
        error.first_line = std::max(1, *jump->number - kAround);
        const int last = std::min(static_cast<int>(lines.size()), *jump->number + kAround);
        for (int i = error.first_line; i <= last; ++i) {
            error.context.emplace_back(lines[static_cast<std::size_t>(i) - 1]);
        }
    }
    return with_warnings();
}

}  // namespace compile
