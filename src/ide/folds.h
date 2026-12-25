#pragma once

#include <cstdint>
#include <optional>
#include <vector>

// 子程序的折叠（IDE 里叫“收缩”）。标志在子程序对象的 +0x10：0x10 是一组的开始，0x20 是一组的结束。
// 用户收缩一个子程序时两个标志都有。首尾是不同子程序的叫“子程序包”，几个子程序收成一行，可以嵌套，只有旧工程里才有。
// 这里只有计算，不访问 IDE。
namespace folds {

inline constexpr std::uint32_t kStart = 0x10;
inline constexpr std::uint32_t kEnd = 0x20;
inline constexpr std::uint32_t kMask = kStart | kEnd;

struct Pack {
    int first;
    int last;
    bool open;  // 没有结束标志，IDE 当作一直到页尾，加在最后的子程序也会收进去
};

// flags 是一页里的子程序依次的标志。返回最外层的子程序包，不包括单独收缩的。前面没有开始的结束标志不算折叠。
inline std::vector<Pack> Packs(const std::vector<std::uint32_t>& flags) {
    std::vector<Pack> packs;
    int depth = 0;
    int first = 0;
    const int count = static_cast<int>(flags.size());
    for (int i = 0; i < count; ++i) {
        const std::uint32_t flag = flags[static_cast<std::size_t>(i)];
        if (depth == 0 && !(flag & kStart)) {
            continue;
        }
        first = depth == 0 ? i : first;
        depth += (flag & kStart ? 1 : 0) - (flag & kEnd ? 1 : 0);
        if (depth == 0 && i > first) {
            packs.push_back({first, i, false});
        }
    }
    if (depth > 0) {
        packs.push_back({first, count - 1, true});
    }
    return packs;
}

// 换掉 [begin, end)，或者两者相等时在第 begin 个前面插入，会不会动到子程序包。返回动到的第一个。
inline std::optional<Pack> Touched(const std::vector<std::uint32_t>& flags, int begin, int end) {
    for (const Pack& pack : Packs(flags)) {
        if (begin < end ? begin <= pack.last && end > pack.first : begin > pack.first && (begin <= pack.last || pack.open)) {
            return pack;
        }
    }
    return std::nullopt;
}

// 前面没有开始的结束标志在哪几个子程序上。
inline std::vector<int> Strays(const std::vector<std::uint32_t>& flags) {
    std::vector<int> strays;
    int depth = 0;
    for (int i = 0; i < static_cast<int>(flags.size()); ++i) {
        const std::uint32_t flag = flags[static_cast<std::size_t>(i)];
        if (depth == 0 && flag == kEnd) {
            strays.push_back(i);
        } else {
            depth += (flag & kStart ? 1 : 0) - (flag & kEnd ? 1 : 0);
        }
    }
    return strays;
}

}  // namespace folds
