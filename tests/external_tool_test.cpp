// open_external_code 里不需要 IDE 和 e-packager 的部分。
//
// 这个程序同时充当假的 e-packager：把自己复制到 <root>\tools\e-packager.exe，按源文件里写的方式表现
// （成功、失败、卡住、崩溃、带子进程、印完结果不退出），用来测超时、中止、清理这些真的 e-packager 不好复现的情况。
//
//   external_tool_test --run <root> <IDE目录> <文件> [超时毫秒] [多少毫秒后中止]
#include <windows.h>

#include <detours.h>

#include <iostream>
#include <thread>
#include <vector>

#include "app_data.h"
#include "check.h"
#include "external_code.h"
#include "ide/checks.h"
#include "mcp.h"
#include "text.h"

using nlohmann::json;
namespace fs = std::filesystem;

namespace {

void Write(const fs::path& path, std::string_view data) {
    fs::create_directories(path.parent_path());
    CHECK(WriteFileBytes(path.wstring(), data));
}

std::string Read(const fs::path& path) {
    return ReadFileBytes(path.wstring(), SIZE_MAX);
}

std::wstring Self() {
    wchar_t path[MAX_PATH];
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    return path;
}

DWORD StartSleeper() {
    std::wstring command = L"\"" + Self() + L"\" sleep";
    STARTUPINFOW startup{sizeof(startup)};
    PROCESS_INFORMATION created{};
    if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &startup,
                        &created)) {
        return 0;
    }
    CloseHandle(created.hThread);
    CloseHandle(created.hProcess);
    return created.dwProcessId;
}

// argv: unpack <源文件> <输出目录> --e-dir <IDE目录> --main-only --no-tool-output
int FakePackager(const std::vector<std::wstring>& args) {
    const std::string source = Read(args[2]);
    const fs::path out = args[3];
    const fs::path ide = args[5];
    WriteFileBytes(L"e-packager.log", "log");  // 真的 e-packager 在工作目录写日志
    const auto mode = [&](const char* name) { return source.find(name) != std::string::npos; };
    if (mode("fail-password")) {
        std::cerr << "unpack failed: encrypted_source_password_required: hint" << std::endl;
        return 1;
    }
    if (mode("fail")) {
        std::cerr << "unpack failed: bad_section_header \xff" << std::endl;
        return 1;
    }
    if (mode("crash")) {
        TerminateProcess(GetCurrentProcess(), 0xC0000005);
    }
    if (mode("child")) {
        Write(ide / "child.pid", std::to_string(StartSleeper()));
    }
    Write(ide / "self.pid", std::to_string(GetCurrentProcessId()));
    if (mode("hang")) {
        Sleep(60000);
        return 0;
    }
    wchar_t desktop[128] = {};
    GetUserObjectInformationW(GetThreadDesktop(GetCurrentThreadId()), UOI_NAME, desktop, sizeof(desktop), nullptr);
    Write(out / L"src" / L"程序集1.txt",
          "\xEF\xBB\xBF.版本 2\r\n.程序集 程序集1\r\n.子程序 甲\r\n.子程序 乙\r\n' " + ToUtf8(desktop) + "\r\n");
    Write(out / L"src" / L"窗口.xml", "<a/>");
    Write(out / L"project" / L".module.json",
          "\xEF\xBB\xBF{\"dependencies\":[{\"kind\":\"elib\",\"name\":\"核心\",\"fileName\":\"krnln\"},"
          "{\"kind\":\"ecom\",\"name\":\"模块\",\"path\":\"Z:\\\\没有.ec\"}]}");
    Write(out / L"AGENTS.md", "x");
    std::cout << "unpack: source_files=1\n";
    std::cerr << "提示: support_command_unresolved: a, library=JsonReader, path=" << std::endl;
    std::cerr << "提示: control_property_decode_failed: form=1" << std::endl;
    if (mode("linger")) {
        Sleep(30000);  // 像查更新那样，结果印完了进程还不退
    }
    return 0;
}

bool Alive(const fs::path& pid_file) {
    const DWORD pid = std::strtoul(Read(pid_file).c_str(), nullptr, 10);
    CHECK(pid != 0);
    const HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (!process) {
        return false;
    }
    const bool alive = WaitForSingleObject(process, 2000) == WAIT_TIMEOUT;
    CloseHandle(process);
    return alive;
}

struct Fixture {
    TestData data;
    const fs::path base = data.path / L"中文 带空格";
    external_code::Options options;

    Fixture() {
        options.root = (base / "root").wstring();
        options.ide_dir = (base / "ide").wstring();
        fs::create_directories(options.root + L"\\tools");
        fs::create_directories(options.ide_dir);
        options.packager_sha256 = checks::Sha256(Read(Self()));
    }
    void Install() { fs::copy_file(Self(), options.root + L"\\tools\\e-packager.exe"); }
    std::wstring Source(const std::wstring& name, const std::string& content) {
        Write(base / L"源" / name, "CNWTEPRG " + content);
        return (base / L"源" / name).wstring();
    }
    // 返回错误说明，成功返回空串。
    std::string Error(const std::wstring& file) {
        try {
            external_code::Open(file, options);
            return {};
        } catch (const ToolError& error) {
            return error.what();
        }
    }
    bool Fails(const std::wstring& file, const char* part) {
        const std::string error = Error(file);
        std::printf("     -> %s\n", error.c_str());
        return error.find(part) != std::string::npos;
    }
};

void TestInput(Fixture& f) {
    CHECK(f.Fails(L"相对.e", "完整路径"));
    CHECK(f.Fails((f.base / "a.txt").wstring(), ".ec"));
    CHECK(f.Fails((f.base / "none.e").wstring(), "没有这个文件"));
    Write(f.base / "locked.ec", "WTLExxxxxxxx");
    CHECK(f.Fails((f.base / "locked.ec").wstring(), "密码"));
    Write(f.base / "junk.e", "hello world, not a project");
    CHECK(f.Fails((f.base / "junk.e").wstring(), "文件头"));
    Write(f.base / "empty.e", "");
    CHECK(f.Fails((f.base / "empty.e").wstring(), "读不了"));
    CHECK(f.Fails(f.Source(L"好.e", "ok"), "install.ps1"));  // 没装
    Write(fs::path(f.options.root) / "tools" / "e-packager.exe", "MZ");
    CHECK(f.Fails(f.Source(L"好.e", "ok"), "SHA-256"));
    fs::remove(fs::path(f.options.root) / "tools" / "e-packager.exe");
}

// 装成 Windows 7：没有给作业对象限速的功能。
auto g_set_job = SetInformationJobObject;
BOOL WINAPI OldSetJob(HANDLE job, JOBOBJECTINFOCLASS type, LPVOID data, DWORD size) {
    if (type == JobObjectNetRateControlInformation) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    return g_set_job(job, type, data, size);
}

// 拦不住 e-packager 联网时不能运行它，也不该让人去装它。
void TestOldWindows(Fixture& f, bool installed) {
    const auto hook = [](auto change) {
        DetourTransactionBegin();
        change(&g_set_job, OldSetJob);
        CHECK(DetourTransactionCommit() == NO_ERROR);
    };
    hook([](auto real, auto ours) { DetourAttach(real, ours); });
    const std::wstring source = f.Source(installed ? L"装了.e" : L"没装.e", "ok");
    const std::string error = f.Error(source);
    hook([](auto real, auto ours) { DetourDetach(real, ours); });
    std::printf("     -> %s\n", error.c_str());
    CHECK(error.find("Windows 10") != std::string::npos && error.find("install.ps1") == std::string::npos);
    CHECK(!fs::exists(fs::path(f.options.ide_dir) / "self.pid"));  // 假的 e-packager 一运行就会写它
}

void TestUnpack(Fixture& f) {
    const std::wstring source = f.Source(L"旧 工程.e", "ok");
    json result = external_code::Open(source, f.options);
    std::printf("%s\n", result.dump(1).c_str());
    const fs::path out = FromUtf8(result["output_dir"].get<std::string>());
    CHECK(out.parent_path() == fs::path(f.options.root) / "external");
    CHECK(out.filename().wstring().starts_with(L"旧 工程-"));
    CHECK(result["cached"] == false);
    CHECK(result["assemblies"] == 1 && result["subs"] == 2 && result["file_count"] == 2);
    CHECK(result["files"].size() == 2);
    CHECK(result["dependencies"].size() == 2 && result["dependencies"][0]["installed"] == false &&
          result["dependencies"][1]["exists"] == false);
    CHECK(result["missing"].dump().find("JsonReader") != std::string::npos);
    CHECK(result["missing"].dump().find("1 个窗口组件") != std::string::npos);
    CHECK(fs::exists(out / "src") && !fs::exists(out / "project") && !fs::exists(out / "AGENTS.md"));
    CHECK(!fs::exists(out.parent_path() / ".tmp"));
    CHECK(Read(out / L"src" / L"程序集1.txt").find("ELinkerPack") != std::string::npos);  // 在独立桌面上
    CHECK(!fs::exists(fs::path(f.options.ide_dir) / "e-packager.log"));                  // 日志没留在 IDE 目录

    CHECK(external_code::Open(source, f.options)["cached"] == true);
    Write(source, "CNWTEPRG ok edited");
    CHECK(external_code::Open(source, f.options)["cached"] == false);

    // 原来就有的日志不删
    Write(fs::path(f.options.ide_dir) / "e-packager.log", "mine");
    Write(source, "CNWTEPRG ok again!");
    external_code::Open(source, f.options);
    CHECK(fs::exists(fs::path(f.options.ide_dir) / "e-packager.log"));

    // 只留最近 5 份，别人放的目录不动
    fs::create_directories(out.parent_path() / "users-own");
    for (int i = 0; i < 6; ++i) {
        Sleep(20);
        external_code::Open(f.Source(L"第" + std::to_wstring(i) + L".ec", "ok"), f.options);
    }
    size_t kept = 0;
    for (const auto& entry : fs::directory_iterator(out.parent_path())) {
        kept += fs::exists(entry.path() / ".elinker.json");
    }
    CHECK(kept == 5);
    CHECK(!fs::exists(out) && fs::exists(out.parent_path() / "users-own"));
}

void TestFailures(Fixture& f) {
    CHECK(f.Fails(f.Source(L"p.e", "fail-password"), "密码"));
    CHECK(f.Fails(f.Source(L"f.e", "fail"), "bad_section_header"));
    CHECK(f.Fails(f.Source(L"c.e", "crash"), "0xC0000005"));
    CHECK(!fs::exists(fs::path(f.options.root) / "external" / ".tmp"));

    // 印完结果不退出的，不陪它等
    ULONGLONG start = GetTickCount64();
    CHECK(f.Error(f.Source(L"l.e", "linger")).empty());
    CHECK(GetTickCount64() - start < 5000);
    CHECK(!Alive(fs::path(f.options.ide_dir) / "self.pid"));

    f.options.timeout_ms = 1500;
    CHECK(f.Fails(f.Source(L"h.e", "hang child"), "超过 1 秒"));
    CHECK(!Alive(fs::path(f.options.ide_dir) / "self.pid"));
    CHECK(!Alive(fs::path(f.options.ide_dir) / "child.pid"));
    f.options.timeout_ms = 60000;

    // 同时来两个：后到的立即被拒绝；服务停止时正在跑的立即中止
    f.options.cancel = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    fs::remove(fs::path(f.options.ide_dir) / "child.pid");
    const std::wstring slow = f.Source(L"s.e", "hang child");
    const std::wstring other = f.Source(L"o.e", "ok");
    std::string first;
    std::thread thread([&] { first = f.Error(slow); });
    for (int i = 0; i < 200 && !fs::exists(fs::path(f.options.ide_dir) / "child.pid"); ++i) {
        Sleep(20);
    }
    CHECK(f.Fails(other, "另一个解包"));
    start = GetTickCount64();
    SetEvent(f.options.cancel);
    thread.join();
    CHECK(GetTickCount64() - start < 3000);
    CHECK(first.find("中止") != std::string::npos);
    CHECK(!Alive(fs::path(f.options.ide_dir) / "child.pid"));
    CloseHandle(f.options.cancel);
    f.options.cancel = nullptr;
    CHECK(f.Error(other).empty());
}

void TestSummary(Fixture& f) {
    const fs::path tree = f.base / "tree";
    for (int i = 0; i < 70; ++i) {
        Write(tree / "src" / (i < 40 ? L"甲" : L"乙") / (std::to_wstring(i) + L".txt"),
              std::string(".程序集 a\r\n") + std::string(i, '\n') + ".子程序 b");
    }
    const json result = external_code::Summarize(tree.wstring());
    CHECK(result["file_count"] == 70 && result["assemblies"] == 70 && result["subs"] == 70);
    CHECK(result["folders"].size() == 2 && result["folders"][0]["files"].get<int>() + result["folders"][1]["files"].get<int>() == 70);
    CHECK(result["largest_files"].size() == 20 && result["largest_files"][0]["lines"] == 71);
    CHECK(!result.contains("files"));
}

int Run(const std::vector<std::wstring>& args) {
    external_code::Options options;
    options.root = args[2];
    options.ide_dir = args[3];
    if (args.size() > 5) {
        options.timeout_ms = std::stoul(args[5]);
    }
    std::thread canceller;
    if (args.size() > 6) {
        options.cancel = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        canceller = std::thread([&] {
            Sleep(std::stoul(args[6]));
            SetEvent(options.cancel);
        });
    }
    json result;
    try {
        result = external_code::Open(args[4], options);
    } catch (const ToolError& error) {
        result = {{"error", error.what()}};
    }
    std::cout << result.dump() << std::endl;
    if (canceller.joinable()) {
        canceller.join();
    }
    return 0;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    const std::vector<std::wstring> args(argv, argv + argc);
    if (argc > 1 && args[1] == L"sleep") {
        Sleep(60000);
        return 0;
    }
    if (argc > 3 && args[1] == L"unpack") {
        return FakePackager(args);
    }
    if (argc > 4 && args[1] == L"--run") {
        return Run(args);
    }
    SetConsoleOutputCP(CP_UTF8);
    Fixture fixture;
    try {
        TestInput(fixture);
        TestOldWindows(fixture, false);
        fixture.Install();
        TestOldWindows(fixture, true);
        TestUnpack(fixture);
        TestFailures(fixture);
        TestSummary(fixture);
    } catch (const std::exception& error) {
        std::printf("FAIL 意外的异常：%s\n", error.what());
        ++g_failures;
    }
    return Failures();
}
