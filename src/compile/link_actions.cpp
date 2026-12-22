#include "compile/link_actions.h"

#include <algorithm>
#include <cctype>
#include <string>

namespace compile {
namespace {

// 取出下一个以空格分隔的词，引号里的空格不算分隔，结果不含引号。
std::string NextWord(std::string_view& text) {
    text.remove_prefix(std::min(text.find_first_not_of(" \t"), text.size()));
    std::string word;
    bool quoted = false;
    while (!text.empty() && (quoted || (text.front() != ' ' && text.front() != '\t'))) {
        if (text.front() == '"') {
            quoted = !quoted;
        } else {
            word += static_cast<char>(std::tolower(static_cast<unsigned char>(text.front())));
        }
        text.remove_prefix(1);
    }
    return word;
}

// 只用来启动后面那个程序的词，跳过它们才是真正执行的命令。
bool IsLauncher(const std::string& word) {
    return word.empty() || word == "$(start)" || word == "$(cmd_start)" || word == "cmd" || word == "cmd.exe" ||
           word == "start" || word == "start.exe" || word == "title" || word.starts_with('/');
}

}  // namespace

bool StartsTarget(std::string_view ini) {
    while (!ini.empty()) {
        const std::size_t end = std::min(ini.find('\n'), ini.size());
        std::string_view line = ini.substr(0, end);
        ini.remove_prefix(std::min(end + 1, ini.size()));

        line = line.substr(0, line.find('\r'));
        line.remove_prefix(std::min(line.find_first_not_of(" \t"), line.size()));
        const std::size_t equals = line.find('=');
        if (!line.starts_with("post_link_action") || equals == std::string_view::npos) {
            continue;
        }
        line.remove_prefix(equals + 1);
        std::string command;
        while (!line.empty() && IsLauncher(command)) {
            command = NextWord(line);
        }
        if (command == "$(target)" || command == "$(target_file)" || command == "$(target_non_quoted)") {
            return true;
        }
    }
    return false;
}

}  // namespace compile
