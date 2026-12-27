#include "debug_output.h"

#include <windows.h>

#include <algorithm>
#include <charconv>
#include <cstring>

namespace {

// at 处的一个字符：GBK 占几个字节，转成 UTF-8 最多占几个。
struct Char {
    std::size_t gbk;
    std::size_t utf8;
};

Char CharAt(std::string_view text, std::size_t at) {
    const auto byte = [&](std::size_t i) { return static_cast<unsigned char>(text[i]); };
    if (byte(at) < 0x80) {
        return {1, 1};
    }
    const bool pair = byte(at) > 0x80 && byte(at) < 0xFF && at + 1 < text.size() && byte(at + 1) >= 0x40 &&
                      byte(at + 1) != 0x7F && byte(at + 1) != 0xFF;
    return {pair ? 2u : 1u, 3};
}

// 从 begin 起最多取到哪里，转成 UTF-8 以后不超过 limit。begin 要在字符的开头。
std::size_t Fit(std::string_view text, std::size_t begin, std::size_t limit) {
    std::size_t at = begin;
    for (std::size_t used = 0; at < text.size();) {
        const Char next = CharAt(text, at);
        if ((used += next.utf8) > limit) {
            break;
        }
        at += next.gbk;
    }
    return at;
}

std::size_t Cost(std::string_view text) {
    std::size_t cost = 0;
    for (std::size_t at = 0; at < text.size();) {
        const Char next = CharAt(text, at);
        cost += next.utf8;
        at += next.gbk;
    }
    return cost;
}

// 最后一段从哪里开始：尽量是整行，连最后一行都放不下时取它的末尾。
// GBK 双字节字符的第二个字节不会是 \n，所以行首一定是字符的开头。
std::size_t TailBegin(std::string_view text, std::size_t limit) {
    std::size_t begin = text.size();
    for (std::size_t left = limit; begin > 0;) {
        const std::size_t previous = begin >= 2 ? text.rfind('\n', begin - 2) : std::string_view::npos;
        std::size_t line = previous == std::string_view::npos ? 0 : previous + 1;
        std::size_t cost = Cost(text.substr(line, begin - line));
        if (cost <= left) {
            left -= cost;
            begin = line;
            continue;
        }
        if (begin == text.size()) {
            for (; cost > left; ) {
                const Char next = CharAt(text, line);
                cost -= next.utf8;
                line += next.gbk;
            }
            begin = line;
        }
        break;
    }
    return begin;
}

}  // namespace

std::optional<std::string> ReadDebugText(void* process, const void* address) {
    constexpr std::size_t kPage = 4096;
    constexpr std::string_view kMark = "* ";
    std::string text;
    char part[kPage];
    const char* end = nullptr;
    // 比缓冲区还长的留不下来，Append 会标记 lost，不用再往后读。
    while (!end && text.size() <= DebugOutput::kCapacity) {
        // 每次只读到这一页的末尾：后面一页可能不存在，跨页读会整个失败。
        const auto at = reinterpret_cast<std::uintptr_t>(address) + text.size();
        const std::size_t size = kPage - at % kPage;
        SIZE_T done = 0;
        if (!ReadProcessMemory(process, reinterpret_cast<const void*>(at), part, size, &done) || done == 0) {
            break;
        }
        end = static_cast<const char*>(std::memchr(part, 0, done));
        text.append(part, end ? static_cast<std::size_t>(end - part) : done);
        if (text.size() >= kMark.size() && !text.starts_with(kMark)) {
            return std::nullopt;
        }
    }
    if (!text.starts_with(kMark)) {
        return std::nullopt;
    }
    text.erase(0, kMark.size());
    return text;
}

void DebugOutput::Begin() {
    ++run_;
    begin_ = 0;
    lost_at_.reset();
    std::string().swap(data_);
}

void DebugOutput::Append(std::string_view text) noexcept {
    try {
        data_.reserve(data_.size() + text.size() + 1);  // 后面都不再分配内存
    } catch (...) {
        lost_at_ = end();
        return;
    }
    data_ += text;
    if (!text.ends_with('\n')) {
        data_ += '\n';
    }
    if (data_.size() <= capacity_) {
        return;
    }
    // 一次多丢一些，不用每来一条都把后面的往前挪。
    const std::size_t extra = data_.size() - capacity_ + capacity_ / 16;
    const std::size_t line = data_.find('\n', extra - 1);
    const std::size_t dropped = line == std::string::npos ? data_.size() : line + 1;
    data_.erase(0, dropped);
    begin_ += dropped;
}

std::string DebugOutput::Cursor(std::uint64_t offset) const {
    return std::to_string(owner_) + "-" + std::to_string(run_) + "-" + std::to_string(offset);
}

std::optional<DebugOutput::Position> DebugOutput::Parse(std::string_view cursor) const {
    std::uint64_t parts[3];
    for (int i = 0; i < 3; ++i) {
        const char* const last = cursor.data() + cursor.size();
        const auto [next, error] = std::from_chars(cursor.data(), last, parts[i]);
        if (error != std::errc() || (i < 2 ? next == last || *next != '-' : next != last)) {
            return std::nullopt;
        }
        cursor.remove_prefix(static_cast<std::size_t>(next - cursor.data()) + (i < 2 ? 1 : 0));
    }
    if (parts[0] != owner_ || parts[1] != run_ || parts[2] > end()) {
        return Position{false, 0};
    }
    return Position{true, parts[2]};
}

std::optional<DebugOutput::Part> DebugOutput::Read(const std::optional<std::string>& cursor) const {
    Part part;
    std::size_t from;
    if (cursor) {
        const auto position = Parse(*cursor);
        if (!position) {
            return std::nullopt;
        }
        part.other_run = !position->same_run;
        const bool dropped = position->offset < begin_;
        part.lost = dropped || (lost_at_ && position->offset <= *lost_at_);
        from = dropped ? 0 : static_cast<std::size_t>(position->offset - begin_);
    } else {
        from = TailBegin(data_, max_read_);
        part.lost = begin_ > 0 || lost_at_;
        part.skipped = from > 0;
    }
    const std::size_t to = Fit(data_, from, max_read_);
    part.text = data_.substr(from, to - from);
    part.next_cursor = Cursor(begin_ + to);
    part.has_more = to < data_.size();
    return part;
}

bool DebugOutput::HasAfter(const std::string& cursor) const {
    const auto position = Parse(cursor);
    return !position || position->offset < end();
}
