// 核对主程序的内部入口。用一段假的代码：别的插件挂钩以后，哪些还能用，不能用时说不说得清是谁改的。
#include "ide/entries.h"

#include <windows.h>

#include <cstring>
#include <initializer_list>
#include <vector>

#include "check.h"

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
    return Failures();
}
