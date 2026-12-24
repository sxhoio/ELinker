// 多进程测试公用：用子进程代替一个个 IDE，从标准输入给它命令。
#pragma once

#include <winsock2.h>
#include <windows.h>
#include <detours.h>
#include <tlhelp32.h>

#include <chrono>
#include <string>

#include "check.h"
#include "instances.h"

using Clock = std::chrono::steady_clock;

inline double Milliseconds(Clock::duration time) {
    return std::chrono::duration<double, std::milli>(time).count();
}

// 从 PowerShell 启动时会带着调试权限，有它就能打开任何进程，下面的 LockProcess 就不起作用了。
inline void DropPrivileges() {
    HANDLE token = nullptr;
    OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES, &token);
    AdjustTokenPrivileges(token, TRUE, nullptr, 0, nullptr, nullptr);
    CloseHandle(token);
}

// 让自己登记端口以后停一会儿再往下做。停的时候别的 IDE 已经看得到它，会来通知它。
inline DWORD g_announce_delay = 0;
inline decltype(&SetWindowLongW) g_set_window_long = SetWindowLongW;

inline LONG WINAPI SlowSetWindowLong(HWND window, int index, LONG value) {
    const LONG old = g_set_window_long(window, index, value);
    if (index == 0 && HIWORD(value) == instances::SharedPort()) Sleep(g_announce_delay);
    return old;
}

inline void SlowDownAnnounce(DWORD delay) {
    g_announce_delay = delay;
    DetourTransactionBegin();
    DetourAttach(&g_set_window_long, SlowSetWindowLong);
    DetourTransactionCommit();
}

// 本进程异常退出时，子进程也一起结束。
inline void KillChildrenOnExit() {
    const HANDLE job = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits));
    AssignProcessToJobObject(job, GetCurrentProcess());
}

// 进程有几个线程。不算系统载入程序时开的那几个，它们从 ntdll 里开始执行，空闲一会儿就退出。
inline int ThreadCount(DWORD process) {
    const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");  // 每个进程里的地址都一样
    const auto query = reinterpret_cast<LONG(NTAPI*)(HANDLE, int, void*, ULONG, ULONG*)>(
        reinterpret_cast<void*>(GetProcAddress(ntdll, "NtQueryInformationThread")));
    const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    THREADENTRY32 entry{};
    entry.dwSize = sizeof(entry);
    int count = 0;
    for (BOOL more = Thread32First(snapshot, &entry); more; more = Thread32Next(snapshot, &entry)) {
        if (entry.th32OwnerProcessID != process) continue;
        const HANDLE thread = OpenThread(THREAD_QUERY_INFORMATION, FALSE, entry.th32ThreadID);
        void* start = nullptr;
        query(thread, 9, &start, sizeof(start), nullptr);  // ThreadQuerySetWin32StartAddress
        CloseHandle(thread);
        HMODULE module = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           static_cast<const wchar_t*>(start), &module);
        count += module != ntdll;
    }
    CloseHandle(snapshot);
    return count;
}

class Child {
public:
    explicit Child(const wchar_t* mode = L"--ide") {
        SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
        HANDLE in = nullptr, out = nullptr;
        CreatePipe(&in, &input_, &inherit, 0);
        CreatePipe(&output_, &out, &inherit, 0);
        SetHandleInformation(input_, HANDLE_FLAG_INHERIT, 0);
        SetHandleInformation(output_, HANDLE_FLAG_INHERIT, 0);
        wchar_t path[MAX_PATH];
        GetModuleFileNameW(nullptr, path, MAX_PATH);
        std::wstring command = L"\"" + std::wstring(path) + L"\" " + mode;
        // 只继承这两个句柄。别的线程正在用的连接要是也被继承，就关不掉了，会占住服务端的线程。
        HANDLE handles[] = {in, out};
        SIZE_T size = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
        std::string buffer(size, '\0');
        const auto attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(buffer.data());
        InitializeProcThreadAttributeList(attributes, 1, 0, &size);
        UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, handles, sizeof(handles), nullptr, nullptr);
        STARTUPINFOEXW startup{};
        startup.StartupInfo.cb = sizeof(startup);
        startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        startup.StartupInfo.hStdInput = in;
        startup.StartupInfo.hStdOutput = out;
        startup.lpAttributeList = attributes;
        CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT,
                       nullptr, nullptr, &startup.StartupInfo, &process_);
        DeleteProcThreadAttributeList(attributes);
        CloseHandle(in);
        CloseHandle(out);
    }
    ~Child() {
        Kill();
        WaitForSingleObject(process_.hProcess, 5000);  // 结束进程是异步的，端口要等它真正退出才释放
        CloseHandle(process_.hThread);
        CloseHandle(process_.hProcess);
        CloseHandle(input_);
        CloseHandle(output_);
    }
    Child(const Child&) = delete;

    DWORD id() const { return process_.dwProcessId; }
    HANDLE handle() const { return process_.hProcess; }

    // 等它开始处理命令。
    bool Ready() const {
        ready_ = ready_ || Read() == "ok";
        return ready_;
    }
    // 读子进程输出的一行。
    std::string Read() const {
        std::string line;
        char byte;
        DWORD size;
        while (ReadFile(output_, &byte, 1, &size, nullptr) && size == 1 && byte != '\n') {
            if (byte != '\r') line += byte;
        }
        return line;
    }
    // 执行一个命令，返回在它的主线程上用了多少毫秒。
    double Do(const std::string& command) const {
        Begin(command);
        return End();
    }
    // 发出命令，不等它做完。之后要调用 End。
    void Begin(const std::string& command) const {
        CHECK(Ready());
        const std::string line = command + "\n";
        DWORD size;
        WriteFile(input_, line.data(), static_cast<DWORD>(line.size()), &size, nullptr);
    }
    double End() const { return std::atof(Read().c_str()); }
    void Kill() const { TerminateProcess(process_.hProcess, 1); }
    void Suspend() const { Call("NtSuspendProcess"); }
    void Resume() const { Call("NtResumeProcess"); }

    // 它自己的端口，还没登记时为 0。
    int port() const {
        for (const instances::Instance& each : instances::List()) {
            if (each.process_id == id()) return each.port;
        }
        return 0;
    }
private:
    void Call(const char* name) const {
        reinterpret_cast<LONG(NTAPI*)(HANDLE)>(reinterpret_cast<void*>(
            GetProcAddress(GetModuleHandleW(L"ntdll.dll"), name)))(process_.hProcess);
    }

    PROCESS_INFORMATION process_{};
    HANDLE input_ = nullptr, output_ = nullptr;
    mutable bool ready_ = false;
};
