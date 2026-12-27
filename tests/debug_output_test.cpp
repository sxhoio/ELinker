// 调试输出的缓冲区和 cursor。不需要 IDE。
#include "debug_output.h"

#include <cstring>
#include <string>

#include "check.h"
#include "ide/gbk.h"

namespace {

using Part = DebugOutput::Part;

Part Read(const DebugOutput& output, const std::optional<std::string>& cursor = std::nullopt) {
    const auto part = output.Read(cursor);
    CHECK_QUIET(part.has_value());
    return part.value_or(Part());
}

std::string Repeat(const std::string& text, int count) {
    std::string all;
    for (int i = 0; i < count; ++i) all += text;
    return all;
}

const std::string kHan = "\xBA\xBA";  // “汉”的 GBK

void TestBasic() {
    DebugOutput output(7);
    Part part = Read(output);
    CHECK(part.text.empty() && !part.has_more && !part.lost && !part.skipped && !part.other_run);
    const std::string old = part.next_cursor;

    output.Begin();
    output.Append("a");
    output.Append("");
    output.Append("b\r\nc");
    output.Append("d\r\n");
    part = Read(output);
    CHECK(part.text == "a\n\nb\r\nc\nd\r\n");
    CHECK(!part.has_more && !part.skipped && part.next_cursor == output.EndCursor());
    CHECK(!output.HasAfter(part.next_cursor) && Read(output, part.next_cursor).text.empty());
    output.Append("e");
    CHECK(output.HasAfter(part.next_cursor) && Read(output, part.next_cursor).text == "e\n");

    part = Read(output, old);
    CHECK(part.other_run && !part.lost && part.text.starts_with("a\n"));
    CHECK(!Read(output, output.StartCursor()).other_run);
    CHECK(Read(output, "8-1-0").other_run);       // 别的进程的
    CHECK(Read(output, "7-1-999999").other_run);  // 比现有的还多
    const std::string end = output.EndCursor();
    output.Begin();
    CHECK(Read(output, end).other_run && Read(output, end).text.empty());
}

void TestBadCursor() {
    DebugOutput output(7);
    output.Begin();
    for (const char* bad : {"", "7", "7-1", "7-1-", "7-1-x", "7-1-0x", "7-1-0-", "-7-1-0", "7--1-0", " 7-1-0", "7-1-99999999999999999999999"}) {
        CHECK(!output.Read(std::string(bad)));
    }
}

// 一直读到完，各段接起来。
std::string ReadAll(const DebugOutput& output, std::size_t limit) {
    std::string all;
    std::string cursor = output.StartCursor();
    for (bool more = true; more;) {
        const Part part = Read(output, cursor);
        const std::string utf8 = GbkToUtf8(part.text);
        CHECK_QUIET(utf8.size() <= limit && !part.text.empty());
        CHECK_QUIET(utf8.find("\xEF\x9C") == std::string::npos);  // GbkToUtf8 给坏字节的编码
        all += part.text;
        cursor = part.next_cursor;
        more = part.has_more;
    }
    return all;
}

void TestSplit() {
    for (const std::size_t limit : {10u, 11u, 12u, 13u}) {
        DebugOutput output(1, 1000, limit);
        output.Begin();
        const std::string line = "x" + Repeat(kHan, 9) + "yz";
        output.Append(line);
        output.Append(line);
        CHECK(ReadAll(output, limit) == line + "\n" + line + "\n");
        // 最后一行放不下时取它的末尾，汉字完整。
        const Part tail = Read(output);
        CHECK(tail.skipped && !tail.has_more && !tail.text.empty() && GbkToUtf8(tail.text).size() <= limit);
        CHECK(tail.text.ends_with("yz\n") && (tail.text.size() - 3) % 2 == 0);
    }
    DebugOutput output(1, 1000, 10);
    output.Begin();
    for (const char* each : {"1111", "2222", "3333"}) output.Append(each);
    CHECK(Read(output).text == "2222\n3333\n" && Read(output).skipped);
    const Part head = Read(output, output.StartCursor());
    CHECK(head.text == "1111\n2222\n" && head.has_more);
}

void TestDrop() {
    DebugOutput output(1, 1600, 100000);
    output.Begin();
    const std::string start = output.StartCursor();
    std::string all;
    std::string middle;
    for (int i = 0; i < 1000; ++i) {
        const std::string line = std::to_string(i) + kHan;
        output.Append(line);
        all += line + "\n";
        if (i == 990) middle = output.EndCursor();
    }
    const Part part = Read(output, start);
    CHECK(part.lost && !part.other_run && part.text.size() <= 1600 && part.text.size() >= 1400);
    CHECK(all.ends_with("\n" + part.text));  // 从整行开始，最后的都在
    CHECK(Read(output).lost && !Read(output, middle).lost && Read(output, middle).text.starts_with("991"));
    output.Append(std::string(5000, 'x'));  // 一条就超过上限
    CHECK(Read(output, middle).lost && Read(output, middle).text.empty());
    output.Begin();
    CHECK(!Read(output).lost && !Read(output, output.StartCursor()).lost);
}

void TestNoMemory() {
    DebugOutput output(1);
    output.Begin();
    output.Append("a");
    const std::string before = output.EndCursor();
    output.Append(std::string_view("x", std::string().max_size()));  // 分配不了，不会去读内容
    CHECK(Read(output).lost && Read(output).text == "a\n");
    output.Append("b");
    CHECK(Read(output, before).lost && Read(output, before).text == "b\n");
    CHECK(!Read(output, output.EndCursor()).lost);
    output.Begin();
    CHECK(!Read(output).lost);
}

// 从进程里读一条输出。用自己当被调试的程序。
void TestReadText() {
    constexpr std::size_t kPage = 4096;
    constexpr std::size_t kPages = 60;
    // 最后一页读不了。
    char* const memory = static_cast<char*>(VirtualAlloc(nullptr, (kPages + 1) * kPage, MEM_RESERVE, PAGE_NOACCESS));
    CHECK_QUIET(memory && VirtualAlloc(memory, kPages * kPage, MEM_COMMIT, PAGE_READWRITE));
    char* const end = memory + kPages * kPage;
    const auto put = [&](std::size_t before_end, const std::string& text) {
        std::memset(memory, 0x7F, kPages * kPage);
        std::memcpy(end - before_end, text.data(), text.size());
        return ReadDebugText(GetCurrentProcess(), end - before_end);
    };
    using namespace std::string_literals;
    CHECK(put(100, "* abc\0def"s) == "abc");
    CHECK(put(100, "* \0"s) == "");
    CHECK(put(100, "* a\r\n"s + kHan + "\0"s) == "a\r\n" + kHan);
    // 不是“输出调试文本”的
    CHECK(!put(100, "abc\0"s) && !put(100, "*abc\0"s) && !put(100, "*\0"s) && !put(100, "\0"s) && !put(100, "*\0 \0"s));
    // 跨页：开头的两个字节也可能分在两页；结尾正好在页末；一直到读不了的地方都没有 0
    CHECK(put(kPage + 1, "* abc\0"s) == "abc");
    CHECK(put(kPage + 3, "* abc\0"s) == "abc");
    CHECK(put(6, "* abc\0"s) == "abc");
    CHECK(put(5, "* abc"s) == "abc");
    CHECK(!put(1, "*"s));
    // 比调试事件里 16 位的长度还长
    const std::string text = Repeat("0123456789", 20000);
    CHECK(put(kPages * kPage - 7, "* " + text + '\0') == text);
    CHECK(!ReadDebugText(GetCurrentProcess(), end) && !ReadDebugText(GetCurrentProcess(), nullptr));
    CHECK(!ReadDebugText(nullptr, memory));
    VirtualFree(memory, 0, MEM_RELEASE);
}

}  // namespace

int main() {
    SetConsoleOutputCP(CP_UTF8);
    TestBasic();
    TestBadCursor();
    TestSplit();
    TestDrop();
    TestNoMemory();
    TestReadText();
    return Failures();
}
