#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

// 从被调试的程序里读一条“输出调试文本”的内容，address 是它交给 OutputDebugStringA 的文本，process 是进程句柄。
// 一直读到结尾的 0，不看调试事件里的长度：那个长度只有 16 位，有的插件（eide 的 eFix）还会把它清 0。
// 支持库给每条都加了“* ”，返回时去掉；没有它的是别处输出的，读不到的也一样，都返回空。
std::optional<std::string> ReadDebugText(void* process, const void* address);

// 被调试程序最近一次运行的输出，只放在内存里，约定见 docs/mcp-service.md。文本是 GBK。
// 每条以 \n 结尾；太多时从最旧的整行丢起。本身不加锁，由使用者保证同一时间只有一个线程在用。
class DebugOutput {
public:
    static constexpr std::size_t kCapacity = 1024 * 1024;
    static constexpr std::size_t kMaxRead = 32 * 1024;  // 按转成 UTF-8 以后的长度算

    // owner 写进 cursor，用来认出别的进程给的。
    explicit DebugOutput(std::uint32_t owner, std::size_t capacity = kCapacity, std::size_t max_read = kMaxRead)
        : owner_(owner), capacity_(capacity), max_read_(max_read) {}

    // 新的一次运行：清空，并释放内存。
    void Begin();
    // 加一条，末尾没有换行时补上。内存不够时丢掉这一条，读到这里会标记 lost。
    void Append(std::string_view text) noexcept;

    struct Part {
        std::string text;
        std::string next_cursor;
        bool has_more = false;
        bool lost = false;       // 要取的内容里，有的已经丢掉了
        bool other_run = false;  // cursor 不是这次运行的，改为从头读
        bool skipped = false;    // 没有给 cursor，前面还有没列出来的
    };
    // cursor 为空时取最后一段。格式不对时返回空。
    std::optional<Part> Read(const std::optional<std::string>& cursor) const;
    // cursor 后面有没有内容，不是这次运行的当作从头读。
    bool HasAfter(const std::string& cursor) const;

    std::string StartCursor() const { return Cursor(0); }
    std::string EndCursor() const { return Cursor(end()); }

private:
    struct Position {
        bool same_run;
        std::uint64_t offset;
    };
    std::optional<Position> Parse(std::string_view cursor) const;
    std::string Cursor(std::uint64_t offset) const;
    std::uint64_t end() const { return begin_ + data_.size(); }

    const std::uint32_t owner_;
    const std::size_t capacity_;
    const std::size_t max_read_;
    std::uint32_t run_ = 0;
    std::string data_;
    std::uint64_t begin_ = 0;  // data_ 的第一个字节是这次运行的第几个字节，前面的都丢掉了
    std::optional<std::uint64_t> lost_at_;  // 最近一次因为内存不够丢掉的那条，本来在哪里
};
