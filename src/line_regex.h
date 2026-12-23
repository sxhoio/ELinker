// 按行匹配正则表达式。引擎用 Windows 自带的 ICU，用到时才加载，不增加插件体积。
// 回溯用的栈在堆上并有上限，匹配时间也有上限，写得再复杂的表达式也只会报错返回。
#pragma once

#include <chrono>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

class LineRegex {
public:
    // 写法不对、系统没有 ICU、超时、超出栈上限都抛它。说明是 UTF-8，可以直接给调用者看。
    struct Error : std::runtime_error {
        using std::runtime_error::runtime_error;
    };

    // 一次搜索里匹配总共能用的时间。只算匹配本身，不算取代码时等 IDE 的时间。
    static constexpr std::chrono::milliseconds kTimeLimit{1200};

    // patterns 是 UTF-8。一次搜索建一个，所有页面共用。不能跨线程使用。
    LineRegex(const std::vector<std::string>& patterns, bool case_insensitive,
              std::chrono::milliseconds time_limit = kTimeLimit);
    ~LineRegex();
    LineRegex(const LineRegex&) = delete;
    LineRegex& operator=(const LineRegex&) = delete;

    // text 是 UTF-8，用 '\n' 分行。返回：行号（从 1 数起） → 这一行命中了哪几个表达式（从 0 数起，从小到大）。
    // 匹配到空文本不算命中。columns 不为空时，给出每个命中行里最靠前的一处匹配从第几个字符开始（从 0 数起）。
    std::map<int, std::vector<int>> Find(std::string_view text, std::map<int, int>* columns = nullptr);

private:
    struct State;
    std::unique_ptr<State> state_;
};
