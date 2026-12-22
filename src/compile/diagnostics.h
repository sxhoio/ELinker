#pragma once

#include <optional>
#include <string_view>
#include <vector>

#include "compile/compile.h"

namespace compile {

// 从 IDE 的输出里挑出错误信息。jump 是 IDE 报错时跳到的位置，没有跳就为空。文本都是 UTF-8。
std::vector<Diagnostic> ParseDiagnostics(std::string_view output, const std::optional<Host::Line>& jump);

}  // namespace compile
