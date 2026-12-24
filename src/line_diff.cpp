#include "line_diff.h"

#include <algorithm>
#include <map>
#include <optional>

#include "ide/code_text.h"

namespace line_diff {
namespace {

constexpr std::size_t kContext = 3;
// 一段里删除和新增加起来超过这么多行时，不再求最短的改法，先用只出现一次的相同行把它切开。
constexpr int kMaxCost = 2000;
constexpr int kMaxDepth = 8;               // 最多这样切几层
constexpr std::size_t kMaxLines = 500;     // 写出来的内容最多这么多行，大约一万个 token 以内
constexpr std::size_t kMinBlockLines = 15;  // 再挤每一段也有这么多行：@@ 行，前后文各 3 行，删除和新增各 3 行和省略说明

// Myers 的线性空间算法：找出最短改法正中间的一段相同行，两边分别递归。
// 行换成编号以后比较。内存和行数成正比。
class Comparer {
public:
    Comparer(std::vector<int> a, std::vector<int> b, std::size_t ids)
        : removed(a.size()), added(b.size()), a_(std::move(a)), b_(std::move(b)), count_a_(ids), count_b_(ids),
          where_b_(ids) {}

    std::vector<char> removed;  // 旧文本的每一行是不是删掉了
    std::vector<char> added;

    void Compare(int a0, int a1, int b0, int b1, int depth) {
        while (a0 < a1 && b0 < b1 && a_[a0] == b_[b0]) {
            ++a0;
            ++b0;
        }
        while (a0 < a1 && b0 < b1 && a_[a1 - 1] == b_[b1 - 1]) {
            --a1;
            --b1;
        }
        if (a0 < a1 && b0 < b1) {
            if (const std::optional<Snake> snake = Middle(a0, a1, b0, b1)) {
                Compare(a0, a0 + snake->x, b0, b0 + snake->y, depth);
                Compare(a0 + snake->u, a1, b0 + snake->v, b1, depth);
                return;
            }
            if (depth < kMaxDepth && Split(a0, a1, b0, b1, depth)) {
                return;
            }
        }
        std::fill(removed.begin() + a0, removed.begin() + a1, char{1});
        std::fill(added.begin() + b0, added.begin() + b1, char{1});
    }

private:
    struct Snake {
        int x, y, u, v;  // 从 (x, y) 到 (u, v) 的行两边相同，相对这一段的开头
    };

    std::optional<Snake> Middle(int a0, int a1, int b0, int b1) {
        const int n = a1 - a0;
        const int m = b1 - b0;
        const int delta = n - m;
        const bool odd = (delta & 1) != 0;
        const int limit = std::min((n + m + 1) / 2, kMaxCost / 2);
        const int offset = limit + 1;
        forward_.assign(2 * static_cast<std::size_t>(limit) + 3, -1);
        backward_ = forward_;
        int* const vf = forward_.data() + offset;
        int* const vb = backward_.data() + offset;
        vf[1] = vb[1] = 0;
        // 在对角线 k 上走到第 d 步能到的最远处；走不到时是 -1。只走不出格子的路。
        const auto step = [&](const int* v, int k) {
            const int down = v[k + 1] >= 0 && v[k + 1] - k <= m ? v[k + 1] : -1;
            const int right = v[k - 1] >= 0 && v[k - 1] < n ? v[k - 1] + 1 : -1;
            return std::max(down, right);
        };
        for (int d = 0; d <= limit; ++d) {
            for (int k = -d; k <= d; k += 2) {
                int x = step(vf, k);
                const int start = x;
                if (x >= 0) {
                    while (x < n && x - k < m && a_[a0 + x] == b_[b0 + x - k]) {
                        ++x;
                    }
                }
                vf[k] = x;
                const int other = delta - k;
                if (odd && x >= 0 && other > -d && other < d && vb[other] >= 0 && x + vb[other] >= n) {
                    return Snake{start, start - k, x, x - k};
                }
            }
            for (int k = -d; k <= d; k += 2) {
                int x = step(vb, k);
                const int start = x;
                if (x >= 0) {
                    while (x < n && x - k < m && a_[a1 - 1 - x] == b_[b1 - 1 - x + k]) {
                        ++x;
                    }
                }
                vb[k] = x;
                const int other = delta - k;
                if (!odd && x >= 0 && other >= -d && other <= d && vf[other] >= 0 && x + vf[other] >= n) {
                    return Snake{n - x, m - x + k, n - start, m - start + k};
                }
            }
        }
        return std::nullopt;
    }

    // 两边都只出现一次的相同行里，取顺序一致的最长一串当作固定点，固定点之间各自比较。
    bool Split(int a0, int a1, int b0, int b1, int depth) {
        for (int i = a0; i < a1; ++i) {
            ++count_a_[a_[i]];
        }
        for (int j = b0; j < b1; ++j) {
            ++count_b_[b_[j]];
            where_b_[b_[j]] = j;
        }
        struct Anchor {
            int a, b, previous;
        };
        std::vector<Anchor> anchors;
        std::vector<int> tails;  // 长度为 n+1 的串里，结尾在新文本中最靠前的那个固定点
        for (int i = a0; i < a1; ++i) {
            const int id = a_[i];
            if (count_a_[id] != 1 || count_b_[id] != 1) {
                continue;
            }
            const int j = where_b_[id];
            const auto at = std::lower_bound(tails.begin(), tails.end(), j,
                                             [&](int anchor, int value) { return anchors[anchor].b < value; });
            anchors.push_back({i, j, at == tails.begin() ? -1 : *(at - 1)});
            if (at == tails.end()) {
                tails.push_back(static_cast<int>(anchors.size()) - 1);
            } else {
                *at = static_cast<int>(anchors.size()) - 1;
            }
        }
        for (int i = a0; i < a1; ++i) {
            count_a_[a_[i]] = 0;
        }
        for (int j = b0; j < b1; ++j) {
            count_b_[b_[j]] = 0;
        }
        if (tails.empty()) {
            return false;
        }
        // 从后往前比较各段。
        for (int index = tails.back(); index >= 0; index = anchors[index].previous) {
            Compare(anchors[index].a + 1, a1, anchors[index].b + 1, b1, depth + 1);
            a1 = anchors[index].a;
            b1 = anchors[index].b;
        }
        Compare(a0, a1, b0, b1, depth + 1);
        return true;
    }

    std::vector<int> a_;
    std::vector<int> b_;
    std::vector<int> forward_;
    std::vector<int> backward_;
    std::vector<int> count_a_;
    std::vector<int> count_b_;
    std::vector<int> where_b_;
};

// 合在一起写的几处改动：hunks[first, end)。
struct Block {
    std::size_t first;
    std::size_t end;
    std::size_t context;  // @@ 行、前后文和中间没变的行数
    std::size_t full;     // 全部写出来的行数
    std::size_t quota;    // 实际最多写几行
};

// 每处改动的删除和新增各最多写 cap 行时，这一段占几行。
std::size_t Size(const std::vector<Hunk>& hunks, const Block& block, std::size_t cap) {
    const auto side = [&](std::size_t count) { return count > cap ? cap + 1 : count; };  // 多出的一行是省略说明
    std::size_t size = block.context;
    for (std::size_t i = block.first; i < block.end; ++i) {
        size += side(hunks[i].removed.size()) + side(hunks[i].added.size());
    }
    return size;
}

void Write(const std::vector<Hunk>& hunks, const Block& block, std::string& text) {
    const Hunk& first = hunks[block.first];
    const Hunk& last = hunks[block.end - 1];
    const auto range = [](std::size_t start, std::size_t count) {
        // 一行都没有时（原来是空的，或者改完是空的），按惯例写前一行的行号。
        return std::to_string(count ? start : start - 1) + "," + std::to_string(count);
    };
    const std::size_t old_start = static_cast<std::size_t>(first.old_line) - first.before.size();
    const std::size_t new_start = static_cast<std::size_t>(first.new_line) - first.before.size();
    text += "@@ -" +
            range(old_start, static_cast<std::size_t>(last.old_line) + last.removed.size() + last.after.size() - old_start) +
            " +" +
            range(new_start, static_cast<std::size_t>(last.new_line) + last.added.size() + last.after.size() - new_start) +
            " @@\n";

    std::size_t cap = kMaxLines;
    if (block.full > block.quota) {
        // 找出放得下的最大上限。改动太碎、每处只写 1 行都放不下时，写到行数用完为止。
        std::size_t low = 0;
        std::size_t high = block.quota;
        while (low < high) {
            const std::size_t middle = (low + high + 1) / 2;
            if (Size(hunks, block, middle) <= block.quota) {
                low = middle;
            } else {
                high = middle - 1;
            }
        }
        cap = low ? low : kContext;
    }
    const std::size_t quota = block.full > block.quota ? block.quota : block.full;
    std::size_t used = 1;  // @@ 行
    std::size_t removed_left = 0;
    std::size_t added_left = 0;
    for (std::size_t i = block.first; i < block.end; ++i) {
        removed_left += hunks[i].removed.size();
        added_left += hunks[i].added.size();
    }
    const auto line = [&](char mark, const std::string& content) {
        if (used >= quota) {
            return false;
        }
        ++used;
        text += mark + content + "\n";
        return true;
    };
    const auto side = [&](char mark, const std::vector<std::string>& lines, std::size_t& left, const char* kind) {
        const std::size_t shown = std::min(lines.size(), cap);
        for (std::size_t i = 0; i < shown; ++i) {
            if (!line(mark, lines[i])) {
                return false;
            }
            --left;
        }
        if (shown < lines.size()) {
            text += "……（这里省略 " + std::to_string(lines.size() - shown) + " 行" + kind + "）\n";
            left -= lines.size() - shown;
            ++used;
        }
        return true;
    };
    const auto write = [&] {
        for (const std::string& each : first.before) {
            if (!line(' ', each)) {
                return false;
            }
        }
        for (std::size_t i = block.first; i < block.end; ++i) {
            const Hunk& hunk = hunks[i];
            if (!side('-', hunk.removed, removed_left, "删除") || !side('+', hunk.added, added_left, "新增")) {
                return false;
            }
            // 和下一处之间的行：先取这一处后面的，不够的再取下一处前面的末尾。
            std::size_t gap = hunk.after.size();
            if (i + 1 < block.end) {
                gap = static_cast<std::size_t>(hunks[i + 1].old_line - hunk.old_line) - hunk.removed.size();
            }
            for (std::size_t j = 0; j < gap; ++j) {
                const std::string& each =
                    j < hunk.after.size() ? hunk.after[j] : hunks[i + 1].before[hunks[i + 1].before.size() - (gap - j)];
                if (!line(' ', each)) {
                    return false;
                }
            }
        }
        return true;
    };
    if (!write() && (removed_left || added_left)) {
        text += "……（这一段余下的不再列出，其中还有 " + std::to_string(removed_left) + " 行删除、" +
                std::to_string(added_left) + " 行新增）\n";
    }
}

}  // namespace

std::vector<Hunk> Diff(std::string_view old_text, std::string_view new_text) {
    const auto a = code_text::Lines(old_text);
    const auto b = code_text::Lines(new_text);
    std::map<std::string_view, int> ids;
    const auto number = [&](const std::vector<std::string_view>& lines) {
        std::vector<int> numbers;
        numbers.reserve(lines.size());
        for (const std::string_view line : lines) {
            numbers.push_back(ids.try_emplace(line, static_cast<int>(ids.size())).first->second);
        }
        return numbers;
    };
    std::vector<int> a_ids = number(a);
    std::vector<int> b_ids = number(b);
    Comparer comparer(std::move(a_ids), std::move(b_ids), ids.size());
    comparer.Compare(0, static_cast<int>(a.size()), 0, static_cast<int>(b.size()), 0);

    std::vector<Hunk> hunks;
    std::size_t same = 0;  // 上一处改动以后，连续相同的行数
    for (std::size_t i = 0, j = 0; i < a.size() || j < b.size();) {
        if ((i == a.size() || !comparer.removed[i]) && (j == b.size() || !comparer.added[j])) {
            if (!hunks.empty() && hunks.back().after.size() < kContext) {
                hunks.back().after.emplace_back(a[i]);
            }
            ++same;
            ++i;
            ++j;
            continue;
        }
        Hunk hunk{static_cast<int>(i) + 1, static_cast<int>(j) + 1, {}, {}, {}, {}};
        for (std::size_t k = i - std::min(same, kContext); k < i; ++k) {
            hunk.before.emplace_back(a[k]);
        }
        while (i < a.size() && comparer.removed[i]) {
            hunk.removed.emplace_back(a[i++]);
        }
        while (j < b.size() && comparer.added[j]) {
            hunk.added.emplace_back(b[j++]);
        }
        hunks.push_back(std::move(hunk));
        same = 0;
    }
    return hunks;
}

std::string Format(const std::vector<Hunk>& hunks) {
    std::vector<Block> blocks;
    std::size_t removed = 0;
    std::size_t added = 0;
    for (std::size_t i = 0; i < hunks.size(); ++i) {
        const Hunk& hunk = hunks[i];
        removed += hunk.removed.size();
        added += hunk.added.size();
        if (i > 0) {
            const Hunk& previous = hunks[i - 1];
            const auto gap = static_cast<std::size_t>(hunk.old_line - previous.old_line) - previous.removed.size();
            if (gap <= 2 * kContext) {
                blocks.back().end = i + 1;
                blocks.back().context += gap;
                continue;
            }
            blocks.back().context += previous.after.size();
        }
        blocks.push_back({i, i + 1, 1 + hunk.before.size(), 0, 0});
    }
    if (blocks.empty()) {
        return {};
    }
    blocks.back().context += hunks.back().after.size();

    // 段太多时只列前面放得下的几段。
    std::size_t shown = 0;
    std::size_t least = 0;
    for (Block& block : blocks) {
        block.full = Size(hunks, block, static_cast<std::size_t>(-1));
        least += std::min(block.full, kMinBlockLines);
        if (least <= kMaxLines) {
            ++shown;
        }
    }
    // 每一段最多写 quota 行：短的全写，长的平分剩下的行数。
    const auto quota_of = [](const Block& block, std::size_t quota) {
        return std::max(std::min(block.full, quota), std::min(block.full, kMinBlockLines));
    };
    std::size_t low = 0;
    std::size_t high = kMaxLines;
    while (low < high) {
        const std::size_t middle = (low + high + 1) / 2;
        std::size_t total = 0;
        for (std::size_t i = 0; i < shown; ++i) {
            total += quota_of(blocks[i], middle);
        }
        if (total <= kMaxLines) {
            low = middle;
        } else {
            high = middle - 1;
        }
    }
    std::string text;
    bool cut = shown < blocks.size();
    for (std::size_t i = 0; i < shown; ++i) {
        blocks[i].quota = quota_of(blocks[i], low);
        cut = cut || blocks[i].quota < blocks[i].full;
        Write(hunks, blocks[i], text);
    }
    if (cut) {
        text.insert(0, "（内容太长，有省略。差异一共 " + std::to_string(blocks.size()) + " 处，删除 " + std::to_string(removed) +
                           " 行、新增 " + std::to_string(added) + " 行；下面列出 " + std::to_string(shown) + " 处）\n");
    }
    return text;
}

}  // namespace line_diff
