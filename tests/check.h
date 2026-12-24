// 测试用的断言。失败时打印位置，最后由 Failures() 决定退出码。
#pragma once

#include <windows.h>

#include <cstdio>
#include <filesystem>
#include <string>

inline int g_failures = 0;

inline int Failures() {
    std::printf("%d failure(s)\n", g_failures);
    return g_failures == 0 ? 0 : 1;
}

#define CHECK(condition)                                                    \
    do {                                                                    \
        const bool ok = static_cast<bool>(condition);                       \
        std::printf("%s %s:%d %s\n", ok ? "ok  " : "FAIL", __FILE__, __LINE__, #condition); \
        if (!ok) ++g_failures;                                              \
    } while (false)

// 循环里用：只在失败时打印。
#define CHECK_QUIET(condition) \
    do {                       \
        if (!(condition)) CHECK(!#condition); \
    } while (false)

// 把设置和日志引到临时目录，不碰用户真正的文件。同时关掉输出缓冲，卡住时能看出卡在哪。
class TestData {
public:
    TestData() : path(std::filesystem::temp_directory_path() / ("elinker-test-" + std::to_string(GetCurrentProcessId()))) {
        std::setvbuf(stdout, nullptr, _IONBF, 0);
        std::filesystem::create_directories(path / "ELinker");
        SetEnvironmentVariableW(L"LOCALAPPDATA", path.c_str());
        SetEnvironmentVariableW(L"ELINKER_FIRST_PORT", std::to_wstring(first_port).c_str());
    }
    ~TestData() {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }
    const std::filesystem::path path;
    // 每个测试进程用自己的端口段，不碰用户正在用的 IDE，几个测试也能同时跑。
    static inline const int first_port = 20000 + static_cast<int>(GetCurrentProcessId() / 4 % 500) * 20;
};
