// 两段文本逐行比较，以及把结果写成给 AI 看的 unified diff。
#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace line_diff {

// 一处改动：连续删掉的行和在同一位置新增的行。
struct Hunk {
    int old_line;  // 改动开始处在旧文本里的行号，从 1 开始
    int new_line;  // 同上，新文本里的
    std::vector<std::string> removed;
    std::vector<std::string> added;
    // 前后没有变的行，各最多 3 行，不越过相邻的改动。只用于显示。
    std::vector<std::string> before;
    std::vector<std::string> after;
};

// 按行号从小到大给出每一处改动，没有变化时为空。改动很大的一段不再细分，整段算一处。
std::vector<Hunk> Diff(std::string_view old_text, std::string_view new_text);

// 带上下文的 unified diff，离得近的改动合成一段。太长时每一段各自截短，并写明省略了多少行。
std::string Format(const std::vector<Hunk>& hunks);

}  // namespace line_diff
