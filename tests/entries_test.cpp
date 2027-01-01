// 核对主程序的内部入口。用一段假的代码：别的插件挂钩以后，哪些还能用，不能用时说不说得清是谁改的。
#include "ide/entries.h"

#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <stdexcept>
#include <string>
#include <vector>

#include "check.h"
#include "ide/guard.h"

namespace {

using entries::CheckResult;
using entries::Entry;

constexpr char kCode[] = "8B 44 24 08 53 8B 5C 24 08 55 56 57";  // 第 5 个字节处正好断开指令
constexpr char kLong[] = "6A FF 68 ?? ?? ?? ?? 64 A1 00";        // 前两条指令一共 7 个字节

unsigned char* g_page = nullptr;
int g_used = 0;

// 一段新的假代码，后面补 0。
unsigned char* Put(std::initializer_list<int> bytes) {
    unsigned char* const code = g_page + 64 * g_used++;
    std::memset(code, 0, 64);
    int i = 0;
    for (const int byte : bytes) {
        code[i++] = static_cast<unsigned char>(byte);
    }
    return code;
}

unsigned char* Code() {
    return Put({0x8B, 0x44, 0x24, 0x08, 0x53, 0x8B, 0x5C, 0x24, 0x08, 0x55, 0x56, 0x57});
}

unsigned char* Long() {
    return Put({0x6A, 0xFF, 0x68, 0x12, 0x34, 0x56, 0x78, 0x64, 0xA1, 0x00});
}

// 把开头换成跳转，fill 是跟在后面的填充字节。
unsigned char* Hook(unsigned char* code, const void* target, std::initializer_list<int> fill = {}) {
    const auto distance = static_cast<int>(reinterpret_cast<std::uintptr_t>(target) - reinterpret_cast<std::uintptr_t>(code) - 5);
    code[0] = 0xE9;
    std::memcpy(code + 1, &distance, 4);
    int i = 5;
    for (const int byte : fill) {
        code[i++] = static_cast<unsigned char>(byte);
    }
    return code;
}

CheckResult Check(const void* code, const char* signature, int hook_size) {
    const Entry entry{"某函数", code, signature, hook_size};
    return entries::Check({&entry, 1});
}

bool Has(const std::string& text, const char* part) {
    return text.find(part) != std::string::npos;
}

void Self() {}

int __cdecl Two() {
    return 2;
}

DWORD Protection(const void* code) {
    MEMORY_BASIC_INFORMATION info{};
    VirtualQuery(code, &info, sizeof(info));
    return info.Protect;
}

// 增强补丁直接改 e.exe 文件：开头跳到文件里新加的代码，系统函数的调用转到它自己的函数。
void TestPatched(const void* plugin) {
    const auto* const self = reinterpret_cast<const void*>(Self);
    // 和“输出一行”一样：跳转写在 5 个字节的边界上，后面的 nop 停在第三条长指令中间。
    constexpr char kSignature[] = "55 8B EC 6A FF 68 ?? ?? ?? ?? 64 A1 00 00 00 00 50 64";
    const auto code = [] {
        return Put({0x55, 0x8B, 0xEC, 0x6A, 0xFF, 0x68, 1, 2, 3, 4, 0x64, 0xA1, 0, 0, 0, 0, 0x50, 0x64});
    };
    const auto check = [&](const void* address, int patch_size) {
        const Entry entry{"某函数", address, kSignature, 5, patch_size};
        return entries::Check({&entry, 1});
    };
    constexpr int kNop = 0x90;
    const std::initializer_list<int> seven = {kNop, kNop, kNop, kNop, kNop, kNop, kNop};

    CHECK(check(code(), 16).problem.empty());
    CHECK(check(Hook(code(), self), 16).problem.empty());
    const CheckResult patched = check(Hook(code(), self, seven), 16);
    CHECK(patched.problem.empty() && patched.hooked == "某函数（e.exe 自己）");
    // 没有写明能被补丁换掉多少的，和以前一样
    CHECK(Has(check(Hook(code(), self, seven), 0).problem, "偏移 5 应为 68，实际是 90"));
    // nop 不够，后面是别的内容；太多，盖住了下一条指令；填的不是 nop
    CHECK(Has(check(Hook(code(), self, {kNop, kNop, kNop, kNop, kNop, 0x12}), 16).problem, "偏移 10 应为 64，实际是 12"));
    CHECK(Has(check(Hook(code(), self, {kNop, kNop, kNop, kNop, kNop, kNop, kNop, kNop, kNop, kNop, kNop, kNop}), 16).problem,
              "偏移 16 应为 50，实际是 90"));
    CHECK(Has(check(Hook(code(), self, {0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC}), 16).problem, "偏移 5 应为 68，实际是 CC"));
    // 跳到插件和不属于任何文件的内存，不能多换
    CHECK(Has(check(Hook(code(), plugin, seven), 16).problem, "偏移 5 应为 68，实际是 90"));
    CHECK(Has(check(Hook(code(), Put({0xC3}), seven), 16).problem, "偏移 5 应为 68，实际是 90"));

    constexpr char kCall[] = "57 FF 15 ?? ?? ?? ?? 57 FF 15 ?? ?? ?? ?? 6A 01";
    const auto original = [] { return Put({0x57, 0xFF, 0x15, 1, 2, 3, 4, 0x57, 0xFF, 0x15, 5, 6, 7, 8, 0x6A, 0x01}); };
    const auto call = [&](const void* target, int next) {
        unsigned char* const at = Hook(original() + 8, target, {next});
        at[0] = 0xE8;
        return at - 8;
    };
    const auto check_call = [&](const void* address, bool patched_calls) {
        const Entry entry{"某处", address, kCall, 0, 0, patched_calls};
        return entries::Check({&entry, 1}).problem;
    };
    CHECK(check_call(original(), true).empty() && check_call(original(), false).empty());
    CHECK(check_call(call(self, kNop), true).empty());
    CHECK(Has(check_call(call(self, kNop), false), "偏移 8 应为 FF，实际是 E8"));
    CHECK(Has(check_call(call(self, 0xCC), true), "偏移 8 应为 FF，实际是 E8"));       // 后面不是 nop
    CHECK(Has(check_call(call(self, 0x57), true), "偏移 8 应为 FF，实际是 E8"));
    CHECK(Has(check_call(call(plugin, kNop), true), "偏移 8 应为 FF，实际是 E8"));      // 目标不在主程序里
    CHECK(Has(check_call(call(Put({0xC3}), kNop), true), "偏移 8 应为 FF，实际是 E8"));
}

constexpr std::uintptr_t kPump = 0x5C18DD;        // 主循环，补丁换掉了里面的三个系统调用
constexpr std::uintptr_t kChecking = 0x4D8BD9;    // 检查语句的实现
constexpr std::uintptr_t kCounting = 0x4E18E9;    // 数语句的参数
constexpr std::uintptr_t kCheckingCall = 0x4D02FD;  // 检查语句的调用点

// 把整张核对表搬到一份假的 e.exe 上，再改其中几处。
class FakeIde {
public:
    FakeIde() : entries_(entries::Table().begin(), entries::Table().end()) {
        code_ = static_cast<unsigned char*>(
            VirtualAlloc(nullptr, kSlot * entries_.size(), MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
        for (std::size_t i = 0; i < entries_.size(); ++i) {
            unsigned char* const code = code_ + kSlot * i;
            addresses_.push_back(reinterpret_cast<std::uintptr_t>(entries_[i].address));
            const std::string_view signature = entries_[i].signature;
            for (std::size_t at = 0; at < signature.size(); at += 3) {
                code[at / 3] = signature[at] == '?' ? 0 : static_cast<unsigned char>(std::stoi(std::string(signature.substr(at, 2)), nullptr, 16));
            }
            entries_[i].address = code;
        }
        // 搬走以后距离变了，让它仍然调用主程序里的函数。
        const std::size_t call = Index(kCheckingCall);
        Call(kCheckingCall, reinterpret_cast<const void*>(Self));
        for (int i = 0; i < 5; ++i) {
            char hex[4];
            std::snprintf(hex, sizeof(hex), "%02X ", At(kCheckingCall)[i]);
            call_ += hex;
        }
        call_.pop_back();
        entries_[call].signature = call_;
    }
    ~FakeIde() { VirtualFree(code_, 0, MEM_RELEASE); }
    FakeIde(const FakeIde&) = delete;
    FakeIde& operator=(const FakeIde&) = delete;

    unsigned char* At(std::uintptr_t address) { return code_ + kSlot * Index(address); }
    void Call(std::uintptr_t address, const void* target, int offset = 0) { Hook(At(address) + offset, target)[0] = 0xE8; }
    void Patch() {
        const auto* const self = reinterpret_cast<const void*>(Self);
        for (const int offset : {13, 45, 52}) {
            Call(kPump, self, offset);
            At(kPump)[offset + 5] = 0x90;
        }
        Hook(At(kChecking), self, {0x90, 0x90, 0x90, 0x90, 0x90});
        Hook(At(kCounting), self);
    }
    CheckResult Check() const { return entries::Check(entries_); }

private:
    static constexpr std::size_t kSlot = 128;
    std::size_t Index(std::uintptr_t address) const {
        return static_cast<std::size_t>(std::find(addresses_.begin(), addresses_.end(), address) - addresses_.begin());
    }

    std::vector<Entry> entries_;
    std::vector<std::uintptr_t> addresses_;
    std::string call_;
    unsigned char* code_ = nullptr;
};

// 检查语句的三处只在打了补丁的 e.exe 上核对。没打补丁的，别的插件怎么改都和 1.6.0 一样能用。
void TestCheckingCode(const void* plugin) {
    const auto* const other = reinterpret_cast<const void*>(Two);
    const void* const no_file = Put({0xC3});
    const void* const gone = reinterpret_cast<const void*>(0x1000);  // 最前面的 64 KB 永远不会有内存
    CHECK(reinterpret_cast<std::uintptr_t>(entries::CheckingCode()[0].address) == kCheckingCall + 5 + 0x88D7);
    CHECK(reinterpret_cast<std::uintptr_t>(entries::CheckingCode()[1].address) == kCounting);

    {  // 没打补丁
        const auto usable = [](std::uintptr_t address, auto change) {
            FakeIde ide;
            change(ide, address);
            const CheckResult result = ide.Check();
            return result.problem.empty() && result.hooked.empty();
        };
        for (const std::uintptr_t address : {kChecking, kCounting, kCheckingCall}) {
            CHECK(usable(address, [](FakeIde&, std::uintptr_t) {}));
            for (const void* const target : {plugin, no_file, other, gone}) {
                CHECK(usable(address, [&](FakeIde& ide, std::uintptr_t at) { Hook(ide.At(at), target); }));
                CHECK(usable(address, [&](FakeIde& ide, std::uintptr_t at) { ide.Call(at, target); }));
            }
            CHECK(usable(address, [](FakeIde& ide, std::uintptr_t at) { std::memset(ide.At(at), 0x12, 13); }));
        }
        // 别的地方照样核对
        FakeIde ide;
        ide.At(kPump)[0] = 0x12;
        CHECK(Has(ide.Check().problem, "不符的有 1 处：派发消息的返回地址"));
    }
    {  // 打了补丁
        const auto problem = [](auto change) {
            FakeIde ide;
            ide.Patch();
            change(ide);
            return ide.Check().problem;
        };
        CHECK(problem([](FakeIde&) {}).empty());
        for (const void* const target : {plugin, no_file}) {
            CHECK(problem([&](FakeIde& ide) { Hook(ide.At(kCheckingCall), target); }).empty());
            CHECK(problem([&](FakeIde& ide) { ide.Call(kCheckingCall, target); }).empty());
        }
        CHECK(Has(problem([&](FakeIde& ide) { ide.Call(kCheckingCall, other); }), "不符的有 1 处：检查语句的调用点"));
        CHECK(Has(problem([&](FakeIde& ide) { Hook(ide.At(kCheckingCall), other); }), "不符的有 1 处：检查语句的调用点"));
        CHECK(Has(problem([&](FakeIde& ide) { Hook(ide.At(kCheckingCall), gone); }), "跳到不存在的内存"));
        CHECK(Has(problem([](FakeIde& ide) { ide.At(kChecking)[7] = 0x12; }), "不符的有 1 处：检查语句的实现"));
        CHECK(Has(problem([](FakeIde& ide) { ide.At(kCounting)[6] = 0x12; }), "不符的有 1 处：数语句的参数"));
        // 主循环里只换了一个系统调用，也算打了补丁
        FakeIde ide;
        ide.Call(kPump, other, 52);
        ide.At(kPump)[57] = 0x90;
        ide.Call(kCheckingCall, other);
        CHECK(Has(ide.Check().problem, "不符的有 1 处：检查语句的调用点"));
    }
}

// 检查语句期间临时换回原版的字节，无论怎样结束都要还原。
void TestOriginalCode(const void* plugin) {
    constexpr std::size_t kSize = 64;
    auto* const page = static_cast<unsigned char*>(VirtualAlloc(nullptr, 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
    // 两个函数都返回 1，第二个的开头是 7 个字节。
    constexpr char kFirst[] = "B8 01 00 00 00 C3";
    constexpr char kSecond[] = "55 8B EC 6A 01 58 5D C3";
    unsigned char* const first = page;
    unsigned char* const second = page + kSize;
    const std::vector<Entry> sites = {{"甲", first, kFirst, 5}, {"乙", second, kSecond, 5, 7}};
    const auto fill = [&](const void* first_target, const void* second_target) {
        DWORD ignored;
        VirtualProtect(page, 0x1000, PAGE_EXECUTE_READWRITE, &ignored);
        std::memcpy(first, "\xB8\x01\x00\x00\x00\xC3", 6);
        std::memcpy(second, "\x55\x8B\xEC\x6A\x01\x58\x5D\xC3", 8);
        if (first_target) {
            Hook(first, first_target);
        }
        if (second_target) {
            Hook(second, second_target, {0x90, 0x90});
        }
        VirtualProtect(page, 0x1000, PAGE_EXECUTE_READ, &ignored);
        return std::vector<unsigned char>(page, page + 2 * kSize);
    };
    const auto call = [](const unsigned char* code) { return reinterpret_cast<int(__cdecl*)()>(const_cast<unsigned char*>(code))(); };
    const auto same = [&](const std::vector<unsigned char>& before) {
        return std::memcmp(page, before.data(), before.size()) == 0 && Protection(page) == PAGE_EXECUTE_READ;
    };
    const auto* const two = reinterpret_cast<const void*>(Two);

    {  // 原版：什么都不动，连保护都不改
        const auto before = fill(nullptr, nullptr);
        bool ran = false;
        entries::OriginalCode::During(sites, [&] { ran = same(before) && call(first) == 1 && call(second) == 1; });
        CHECK(ran && same(before));
    }
    {  // 补丁版：期间是原版的，之后还是补丁的
        const auto before = fill(two, two);
        CHECK(entries::Check(sites).problem.empty());
        CHECK(call(first) == 2 && call(second) == 2);
        bool ran = false;
        entries::OriginalCode::During(sites, [&] {
            ran = call(first) == 1 && call(second) == 1 && std::memcmp(second, "\x55\x8B\xEC\x6A\x01\x58\x5D\xC3", 8) == 0;
            entries::OriginalCode::During(sites, [&] { ran = ran && call(first) == 1; });  // 套着用，里面的那次不能提前还原
            ran = ran && call(first) == 1 && call(second) == 1;
        });
        CHECK(ran && same(before) && call(first) == 2 && call(second) == 2);
    }
    {  // 只改了一处
        const auto before = fill(nullptr, two);
        bool ran = false;
        entries::OriginalCode::During(sites, [&] { ran = call(first) == 1 && call(second) == 1; });
        CHECK(ran && same(before) && call(second) == 2);
    }
    {  // 中途抛异常
        const auto before = fill(two, two);
        bool caught = false;
        try {
            entries::OriginalCode::During(sites, [&] {
                CHECK(call(first) == 1);
                throw std::runtime_error("出错");
            });
        } catch (const std::runtime_error&) {
            caught = true;
        }
        CHECK(caught && same(before));
        CHECK(guard::Run([&] { entries::OriginalCode::During(sites, [] { throw 1; }); }) == guard::kCppException);
        CHECK(same(before));
    }
    {  // 中途访问违规：析构函数不执行，也要还原
        const auto before = fill(two, two);
        const DWORD code = guard::Run([&] {
            entries::OriginalCode::During(sites, [&] {
                CHECK(call(second) == 1);
                *static_cast<volatile int*>(nullptr) = 1;
            });
        });
        CHECK(code == EXCEPTION_ACCESS_VIOLATION && same(before) && call(second) == 2);
    }
    {  // 别的插件挂的钩子不动
        const auto before = fill(plugin, nullptr);
        bool ran = false;
        entries::OriginalCode::During(sites, [&] { ran = same(before); });
        CHECK(ran && same(before));
    }
    {  // 后面的代码和表里不同，也不动
        const auto before = fill(two, nullptr);
        const std::vector<Entry> other = {{"甲", first, "B8 01 00 00 00 C2", 5}};
        bool ran = false;
        entries::OriginalCode::During(other, [&] { ran = same(before); });
        CHECK(ran && same(before));
    }
    {  // 第二处改不了：第一处已经还原，work 没有执行
        const auto before = fill(two, nullptr);
        const std::vector<Entry> bad = {sites[0], {"丙", Hook(Code(), two), kCode, 5, 17}};
        bool ran = false;
        bool caught = false;
        try {
            entries::OriginalCode::During(bad, [&] { ran = true; });
        } catch (const std::runtime_error&) {
            caught = true;
        }
        CHECK(caught && !ran && same(before));
        CHECK(entries::TakeSwapFailure() && !entries::TakeSwapFailure());
    }
}

// InlineAssembler 等插件会挂屏蔽语句和检查语句文字，核对表允许它们带或不带填充字节。
void TestPluginHooks(const void* plugin) {
    constexpr std::uintptr_t kMaskStatements = 0x511B50;
    constexpr std::uintptr_t kCheckText = 0x4D0290;
    for (const std::initializer_list<int> mask_fill : {std::initializer_list<int>{}, {0x90, 0x90}, {0xCC, 0xCC}}) {
        for (const std::initializer_list<int> check_fill : {std::initializer_list<int>{}, {0x90}, {0xCC}}) {
            FakeIde ide;
            Hook(ide.At(kMaskStatements), plugin, mask_fill);
            Hook(ide.At(kCheckText), plugin, check_fill);
            const CheckResult result = ide.Check();
            CHECK(result.problem.empty());
            CHECK(Has(result.hooked, "屏蔽语句（KERNEL32.DLL）") && Has(result.hooked, "检查语句文字（KERNEL32.DLL）"));
        }
    }
    // 填充超出被截断的指令边界时仍然报错
    {
        FakeIde ide;
        Hook(ide.At(kMaskStatements), plugin, {0x90, 0x90, 0x90});
        CHECK(Has(ide.Check().problem, "屏蔽语句"));
    }
    {
        FakeIde ide;
        Hook(ide.At(kCheckText), plugin, {0x90, 0x90});
        CHECK(Has(ide.Check().problem, "检查语句文字"));
    }
}

}  // namespace

int main() {
    g_page = static_cast<unsigned char*>(VirtualAlloc(nullptr, 0x2000, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
    const auto* const plugin = reinterpret_cast<const void*>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "GetTickCount"));
    const char* const file = "KERNEL32.DLL";

    {  // 原样
        const CheckResult result = Check(Code(), kCode, 5);
        CHECK(result.problem.empty() && result.hooked.empty());
        CHECK(Check(Long(), kLong, 0).problem.empty());
    }
    {  // 挂了钩子，可以用，记下是谁
        const CheckResult result = Check(Hook(Code(), plugin), kCode, 5);
        CHECK(result.problem.empty());
        CHECK(result.hooked == std::string("某函数（") + file + "）");
    }
    {  // 不放行的入口
        const CheckResult result = Check(Hook(Code(), plugin), kCode, 0);
        CHECK(result.hooked.empty());
        CHECK(Has(result.problem, "被“KERNEL32.DLL”改过"));
        CHECK(Has(result.problem, "支持库配置"));
        CHECK(Has(result.problem, "偏移 0 应为 8B，实际是 E9，跳到 KERNEL32.DLL"));
        CHECK(!Has(result.problem, "换"));
    }
    {  // 被截断的指令剩下的字节：填 int 3、nop，或者没有动
        CHECK(Check(Hook(Long(), plugin, {0xCC, 0xCC}), kLong, 7).problem.empty());
        CHECK(Check(Hook(Long(), plugin, {0x90, 0x90}), kLong, 7).problem.empty());
        CHECK(Check(Hook(Long(), plugin), kLong, 7).problem.empty());
        constexpr char kFixed[] = "83 EC 10 51 8D 4C 24 04 E8";
        const auto fixed = [] { return Put({0x83, 0xEC, 0x10, 0x51, 0x8D, 0x4C, 0x24, 0x04, 0xE8}); };
        CHECK(Check(Hook(fixed(), plugin, {0xCC, 0xCC, 0xCC}), kFixed, 8).problem.empty());
        CHECK(Check(Hook(fixed(), plugin), kFixed, 8).problem.empty());
        // 既不是填充，也不是原来的字节
        CHECK(Has(Check(Hook(fixed(), plugin, {0xCC, 0x12}), kFixed, 8).problem, "偏移 6 应为 24，实际是 12"));
        // 填充超出了被截断的指令
        CHECK(Has(Check(Hook(fixed(), plugin, {0xCC, 0xCC, 0xCC, 0xCC}), kFixed, 8).problem, "偏移 8 应为 E8，实际是 CC"));
    }
    {  // 跳转后面的代码不同，是别的版本
        CHECK(Has(Check(Hook(Code(), plugin, {0x8B, 0x5D}), kCode, 5).problem, "偏移 6 应为 5C，实际是 5D"));
        CHECK(Has(Check(Hook(Code(), plugin, {0xCC}), kCode, 5).problem, "偏移 5 应为 8B，实际是 CC"));
    }
    {  // 先跳到中转的内存，再跳进插件
        const void* const relay = Hook(Put({}), plugin);
        CHECK(Has(Check(Hook(Code(), relay), kCode, 5).hooked, file));
        unsigned char* const indirect = Put({0xFF, 0x25});
        const void* const slot = indirect + 16;
        std::memcpy(indirect + 2, &slot, 4);
        std::memcpy(indirect + 16, &plugin, 4);
        CHECK(Has(Check(Hook(Code(), Hook(Put({}), indirect)), kCode, 5).hooked, file));
        // 不放行的入口开头直接是这种跳转，也说得出是谁
        CHECK(Has(Check(indirect, kCode, 5).problem, "实际是 FF，跳到 KERNEL32.DLL"));
    }
    {  // 落在插件自己申请的内存里，查不出是谁
        const void* const code = Put({0xC3});
        CHECK(Has(Check(Hook(Code(), code), kCode, 5).hooked, "不属于任何文件的内存"));
        const std::string problem = Check(Hook(Code(), code), kCode, 0).problem;
        CHECK(Has(problem, "查不出是哪个插件") && Has(problem, "跳到不属于任何文件的内存"));
        // 从那里再回到主程序，也不能说成主程序的文件被改过
        CHECK(!Has(Check(Hook(Code(), Hook(Put({}), reinterpret_cast<const void*>(Self))), kCode, 0).problem, "文件被改过"));
        unsigned char* const loop = Put({});
        CHECK(Has(Check(Hook(Code(), Hook(loop, loop)), kCode, 5).hooked, "不属于任何文件的内存"));  // 不会一直跟下去
    }
    {  // 跳到不存在的内存：插件卸载了却没有取消挂钩，一调用就出错
        void* const gone = VirtualAlloc(nullptr, 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
        VirtualFree(gone, 0, MEM_RELEASE);
        CHECK(Has(Check(Hook(Code(), gone), kCode, 5).problem, "跳到不存在的内存"));
        CHECK(Has(Check(gone, kCode, 5).problem, "读不到"));
    }
    {  // 跳转写进了主程序的文件
        const auto* const self = reinterpret_cast<const void*>(Self);
        CHECK(Has(Check(Hook(Code(), self), kCode, 5).hooked, "e.exe 自己"));
        CHECK(Check(Hook(Long(), self, {0xCC, 0xCC}), kLong, 7).problem.empty());
        const std::string problem = Check(Hook(Code(), self), kCode, 0).problem;
        CHECK(Has(problem, "e.exe 文件被改过") && !Has(problem, "支持库配置"));
    }
    {  // 别的版本
        const std::string problem = Check(Put({0x55, 0x8B, 0xEC}), kCode, 5).problem;
        CHECK(Has(problem, "可能是别的版本") && Has(problem, "应为 8B，实际是 55") && !Has(problem, "跳到"));
    }
    {  // 几处同时不符：原因和位置都写全，同一个插件只写一次
        const std::vector<Entry> several = {
            {"甲", Hook(Code(), plugin), kCode, 0},
            {"乙", Hook(Code(), plugin), kCode, 5},
            {"丙", Hook(Code(), Put({0xC3})), kCode, 0},
            {"丁", Hook(Code(), plugin), kCode, 0},
            {"戊", Hook(Code(), reinterpret_cast<const void*>(Self)), kCode, 0},
        };
        const CheckResult result = entries::Check(several);
        CHECK(Has(result.problem, "不符的有 4 处：甲（0x"));
        CHECK(Has(result.problem, "；丙（0x") && Has(result.problem, "；丁（0x") && Has(result.problem, "；戊（0x"));
        CHECK(!Has(result.problem, "乙") && Has(result.hooked, "乙"));
        CHECK(Has(result.problem, "被“KERNEL32.DLL”改过") && Has(result.problem, "查不出") && Has(result.problem, "文件被改过"));

        const std::vector<Entry> many(10, Entry{"某函数", Hook(Code(), plugin), kCode, 0});
        const std::string problem = entries::Check(many).problem;
        CHECK(Has(problem, "不符的有 10 处") && problem.ends_with("；还有 2 处没有列出"));
    }
    TestPatched(plugin);
    TestOriginalCode(plugin);
    TestCheckingCode(plugin);
    TestPluginHooks(plugin);
    return Failures();
}
