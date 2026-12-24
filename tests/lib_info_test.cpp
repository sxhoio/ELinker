// 像 IDE 一样加载 ELinker.fne 并检查 GetNewInf 返回的库信息。
// 用法：lib_info_test <ELinker.fne 的路径>
// 期望值在这里单独写一份，不和 src 共用常量。
#include <epl_sdk.h>

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>

namespace {

int g_failures = 0;

void Report(const char* what, bool ok) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) {
        ++g_failures;
    }
}

void ExpectInt(const char* field, long long actual, long long expected) {
    Report(field, actual == expected);
    if (actual != expected) {
        std::printf("     expected %lld, actual %lld\n", expected, actual);
    }
}

void ExpectText(const char* field, const char* actual, std::string_view expected) {
    const std::string_view text = actual ? actual : "(null)";
    Report(field, text == expected);
    if (text != expected) {
        std::printf("     expected \"%s\", actual \"%s\"\n", std::string(expected).c_str(),
                    std::string(text).c_str());
    }
}

// 按 GBK 严格解码；含非法字节或为空时返回空串。
std::wstring FromGbk(const char* text) {
    wchar_t buffer[256];
    if (!text || !MultiByteToWideChar(936, MB_ERR_INVALID_CHARS, text, -1, buffer, 256)) {
        return {};
    }
    return buffer;
}

void CheckLibInfo(const LIB_INFO& info) {
    ExpectInt("m_dwLibFormatVer", info.m_dwLibFormatVer, 20000101);
    ExpectText("m_szGuid", info.m_szGuid, "01A29CB16094762F9E0A5F794AF1C2CF");
    ExpectInt("m_nMajorVersion", info.m_nMajorVersion, 1);
    ExpectInt("m_nMinorVersion", info.m_nMinorVersion, 6);
    ExpectInt("m_nBuildNumber", info.m_nBuildNumber, 2);
    ExpectInt("m_nRqSysMajorVer", info.m_nRqSysMajorVer, 5);
    ExpectInt("m_nRqSysMinorVer", info.m_nRqSysMinorVer, 0);
    ExpectInt("m_nRqSysKrnlLibMajorVer", info.m_nRqSysKrnlLibMajorVer, 5);
    ExpectInt("m_nRqSysKrnlLibMinorVer", info.m_nRqSysKrnlLibMinorVer, 0);

    ExpectText("m_szName", info.m_szName, "ELinker");
    ExpectInt("m_nLanguage (GBK)", info.m_nLanguage, 1);
    Report("m_szExplain is valid GBK",
           FromGbk(info.m_szExplain) == L"易语言 IDE 插件。不是可视化控件库，不提供命令和数据类型。");
    ExpectInt("m_dwState (Windows, IDE plugin)", info.m_dwState, 0x80000100LL);

    ExpectInt("m_nDataTypeCount", info.m_nDataTypeCount, 0);
    ExpectInt("m_nCategoryCount", info.m_nCategoryCount, 0);
    ExpectInt("m_nCmdCount", info.m_nCmdCount, 0);
    ExpectInt("m_nLibConstCount", info.m_nLibConstCount, 0);
    Report("m_pfnRunAddInFn is set", info.m_pfnRunAddInFn != nullptr);
    const char* const name = info.m_szzAddInFnInfo;
    const char* const explain = name + std::strlen(name) + 1;
    const char* const end = explain + std::strlen(explain) + 1;
    Report("add-in name", FromGbk(name) == L"ELinker 设置");
    Report("add-in explain", FromGbk(explain) == L"打开 ELinker 设置页面");
    Report("add-in list ends with two empty strings", end[0] == 0 && end[1] == 0);
    ExpectInt("add-in before IDE is ready", info.m_pfnRunAddInFn(0), 0);

    Report("m_pfnNotify is set", info.m_pfnNotify != nullptr);
    if (info.m_pfnNotify) {
        // 没有初始化过也可能收到清理通知。
        ExpectInt("m_pfnNotify(NL_FREE_LIB_DATA)", info.m_pfnNotify(NL_FREE_LIB_DATA, 0, 0), NR_OK);
        ExpectInt("m_pfnNotify(NL_ADD_NEW_ELEMENT)", info.m_pfnNotify(NL_ADD_NEW_ELEMENT, 0, 0), 0);
        ExpectInt("m_pfnNotify(NL_GET_DEPENDENT_LIBS)", info.m_pfnNotify(NL_GET_DEPENDENT_LIBS, 0, 0), NR_ERR);
    }
}

// 扮演 IDE，只有一个主窗口。
HWND g_frame = nullptr;
INT WINAPI AnswerPlugin(INT message, DWORD, DWORD) {
    return message == NES_GET_MAIN_HWND ? reinterpret_cast<INT>(g_frame) : 0;
}

// IDE 就绪后，日志里有一行版本号和“允许 AI 工具连接”的开关。重复通知时不再写。
void CheckStartLog(PFN_NOTIFY_LIB notify) {
    namespace fs = std::filesystem;
    const DWORD process = GetCurrentProcessId();
    const fs::path root = fs::temp_directory_path() / ("elinker-lib-info-" + std::to_string(process));
    const fs::path log = root / "ELinker" / "logs" / "ELinker.log";
    fs::create_directories(root / "ELinker");
    SetEnvironmentVariableW(L"LOCALAPPDATA", root.c_str());
    SetEnvironmentVariableW(L"ELINKER_FIRST_PORT", std::to_wstring(20000 + process / 4 % 500 * 20).c_str());
    g_frame = CreateWindowW(L"STATIC", L"", WS_OVERLAPPEDWINDOW, 0, 0, 0, 0, nullptr, nullptr, nullptr, nullptr);
    notify(NL_SYS_NOTIFY_FUNCTION, reinterpret_cast<DWORD>(&AnswerPlugin), 0);

    for (const bool allow : {false, true}) {
        std::ofstream(root / "ELinker" / "config.json")
            << R"({"check_updates": false, "allow_connections": )" << (allow ? "true}" : "false}");
        ExpectInt("NL_IDE_READY", notify(NL_IDE_READY, 0, 0), NR_OK);
        ExpectInt("NL_IDE_READY again", notify(NL_IDE_READY, 0, 0), NR_OK);
        notify(NL_UNLOAD_FROM_IDE, 0, 0);  // 会等日志写完

        std::string text;
        {
            std::ifstream file(log, std::ios::binary);
            text.assign(std::istreambuf_iterator<char>(file), {});
        }
        const std::u8string line = std::u8string(u8"] ELinker 1.6.0 开始运行，允许 AI 工具连接：") + (allow ? u8"开" : u8"关") + u8"\r\n";
        const std::string expected(line.begin(), line.end());
        const std::size_t first = text.find(expected);
        Report(allow ? "start is logged, connections on" : "start is logged, connections off",
               first != std::string::npos && first < text.find('\n'));  // 是第一行
        Report("start is logged once", text.find("] ELinker ") == text.rfind("] ELinker "));
        fs::remove(log);
    }
    DestroyWindow(g_frame);
    std::error_code ignored;
    fs::remove_all(root, ignored);
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc != 2) {
        std::puts("usage: lib_info_test <ELinker.fne>");
        return 2;
    }

    const HMODULE library = LoadLibraryW(argv[1]);
    if (!library) {
        std::printf("FAIL LoadLibrary, error %lu\n", GetLastError());
        return 1;
    }

    const auto get_info = reinterpret_cast<PFN_GET_LIB_INFO>(GetProcAddress(library, FUNCNAME_GET_LIB_INFO));
    const LIB_INFO* info = get_info ? get_info() : nullptr;
    Report("GetNewInf returns library info", info != nullptr);
    if (info) {
        CheckLibInfo(*info);
        Report("GetNewInf returns the same pointer", get_info() == info);
        CheckStartLog(info->m_pfnNotify);
    }
    Report("FreeLibrary", FreeLibrary(library) != FALSE);

    std::printf("%d failure(s)\n", g_failures);
    return g_failures == 0 ? 0 : 1;
}
