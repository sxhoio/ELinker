#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

// 支持的几个 e.exe。源码里写死的主程序地址和工程对象的偏移都按 5.95 写，用到时经过这里换成当前版本的。
// 5.95 上什么都不变。
namespace ide_version {

enum class Id {
    k595,         // 认不出来的也当作它，由 entries::Check 拒绝
    k593,         // 5.93，2021 年编译
    k593Patched,  // 5.93 的补丁包里的 e.exe，实际是 2019 年编译的，没有 5.92、5.93 的新功能，对象布局也不同
};

Id Current();
const wchar_t* Name(Id id);  // 给用户看的
// image 是主程序在内存里的样子，从 0x400000 开始。
Id Detect(const unsigned char* image, std::size_t size);

struct Row {
    std::uintptr_t from;  // 5.95 的地址
    std::uintptr_t to_593;
    std::uintptr_t to_patched;
    // 那里的机器码，格式和 entries::Entry::signature 相同。空表示和 5.95 的一样。
    std::string_view code_593{};
    std::string_view code_patched{};

    constexpr std::uintptr_t to(Id id) const { return id == Id::k595 ? from : id == Id::k593 ? to_593 : to_patched; }
    constexpr std::string_view code(Id id) const {
        return id == Id::k595 ? std::string_view() : id == Id::k593 ? code_593 : code_patched;
    }
};
std::span<const Row> Rows();  // 按 from 从小到大
const Row* Find(std::uintptr_t address_595);

// 5.95 的地址换成当前版本的。新写一个地址要同时加到表里，漏了时这里返回 0，ide_version_test 也会失败。
std::uintptr_t Moved(std::uintptr_t address_595);
// moved 是换好的地址，signature 是 5.95 的特征码，返回当前版本的。
std::string_view MovedCode(std::uintptr_t moved, std::string_view signature);

// 工程对象里的偏移。补丁包的那份在 0x15C 后面少了 0x2C 字节，前面的不变。
constexpr std::size_t ProjectField(Id id, std::size_t offset) {
    return id == Id::k593Patched && offset >= 0x188 ? offset - 0x2C : offset;
}
inline std::size_t ProjectField(std::size_t offset) {
    return ProjectField(Current(), offset);
}

}  // namespace ide_version
