#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "function_ref.h"

// export_project 的文件部分：起文件名、核对清单、写入和删除。不碰 IDE，约定见 docs/mcp-service.md 的“工程导出”。
// 路径和文本都是 UTF-8，相对路径用 / 分隔。
namespace export_files {

inline constexpr char kManifest[] = ".elinker-export.json";

// 拒绝导出或写文件失败，文字交给调用者。
struct Problem : std::runtime_error {
    using std::runtime_error::runtime_error;
};
// File::load 读不出这一个，其他照常。
struct Unreadable : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// 按顺序给出不重名、Windows 允许的相对路径。同样的调用顺序得到同样的结果。
class Names {
public:
    // dir 为空表示根目录；extension 带点。name 是工程里的原名。
    std::string Add(std::string_view dir, std::string_view name, std::string_view extension);

private:
    std::set<std::wstring> used_;  // 小写
};

struct File {
    std::string path;
    std::string name;                   // 原名和文件名不同时记在清单里，相同时为空
    std::string text;
    std::function<std::string()> load;  // 有时用它取内容，写到它时才调用
    bool unreadable = false;            // 读不出来：不写，上次导出的保留
};

// 判断清单是不是同一个工程的。
struct Project {
    std::string path_hash;  // 工程路径（不分大小写）的 SHA-256，没保存过时为空
    std::string session;    // 这一次打开的标记
};

struct Summary {
    int added = 0;
    int updated = 0;
    int removed = 0;
    int unchanged = 0;
    std::uint64_t total_bytes = 0;
    std::vector<std::pair<std::string, std::string>> failed;  // 哪一项、原因
};

// 把 files 写进 folder，删掉清单里工程已经没有的旧文件。keep 里的目录（根目录是空串）不删旧文件。
// checkpoint 每写一些文件调用一次，抛异常就中止。summary 随时反映做到了哪里。
// 被拒绝时抛 Problem，什么都没有写。
void Write(const std::filesystem::path& folder, const Project& project, const std::vector<File>& files,
           const std::set<std::string>& keep, FunctionRef<void()> checkpoint, Summary& summary);

}  // namespace export_files
