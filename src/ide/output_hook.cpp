#include "ide/output_hook.h"

#include <windows.h>

#include <detours.h>

#include <array>
#include <cstring>
#include <string_view>

#include "ide/entries.h"

namespace output_hook {
namespace {

// 向输出窗口追加文本；text 为空表示清空，newline 非空时保证以换行结尾。
auto real_append = reinterpret_cast<void(__thiscall*)(void* host, const char* text, const char* newline)>(ide_version::Moved(0x473EC0));

constexpr std::size_t kJumpSize = 5;
const entries::Entry kEntry = entries::ForThisIde({"输出一行", reinterpret_cast<const void*>(real_append),
                            "55 8B EC 6A FF 68 ?? ?? ?? ?? 64 A1 00 00 00 00 50 64 89 25 00 00 00 00 83 EC 08 53 56 57 8B F9 B8 01 00 "
                            "00 00 39 87 04 0A 00 00", kJumpSize, 16});

bool g_kept = false;
std::array<unsigned char, 38> g_rest;  // 常驻时，我们的跳转后面、特征码管到的内容
DWORD g_main_thread = 0;  // 挂上以前设好，以后不变

void __fastcall OnAppend(void* host, void*, const char* text, const char* newline) {
    if (g_watcher) {
        g_watcher(text);
    }
    real_append(host, text, newline);
    // 编译结束时主线程会清空 g_listener，那时调试线程可能正在输出，所以别的线程不看它。
    if (GetCurrentThreadId() == g_main_thread && g_listener) {
        g_listener(text, newline);
    }
}

}  // namespace

bool Verify() {
    if (entries::Compare(kEntry) == std::string_view::npos) {
        return true;
    }
    // 打了增强补丁的 e.exe，开头本来是补丁的跳转，后面填着 nop。我们的跳转盖住它以后，Compare 认不出那是补丁填的。
    // 挂上以前已经核对过，所以只要后面的内容从那以后没有变过就行。
    const auto* const code = static_cast<const unsigned char*>(kEntry.address);
    return g_kept && code[0] == 0xE9 && std::memcmp(code + kJumpSize, g_rest.data(), g_rest.size()) == 0;
}

void Attach() {
    if (!g_kept) {
        g_main_thread = GetCurrentThreadId();
        DetourAttach(reinterpret_cast<void**>(&real_append), reinterpret_cast<void*>(OnAppend));
    }
}

void Detach() {
    if (!g_kept) {
        DetourDetach(reinterpret_cast<void**>(&real_append), reinterpret_cast<void*>(OnAppend));
    }
}

void Keep() {
    std::memcpy(g_rest.data(), static_cast<const unsigned char*>(kEntry.address) + kJumpSize, g_rest.size());
    g_kept = true;
}

}  // namespace output_hook
