// 编进每个测试程序：出任何错都只写 stderr 并以失败退出，绝不弹框打扰用户。
// 不用改测试代码，CMakeLists.txt 给所有可执行目标加上它。
#include <windows.h>

#include <crtdbg.h>
#include <detours.h>

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <initializer_list>

// 排在其他静态对象之前构造。
#pragma warning(disable : 4073)
#pragma init_seg(lib)

namespace {

thread_local char g_thrown[512];  // 本线程最后抛出的异常的 what()
constexpr DWORD kCppException = 0xE06D7363;

// 不经过 C 运行库，堆或流已经坏了也能写出来。
void Say(const char* text) {
    DWORD written;
    WriteFile(GetStdHandle(STD_ERROR_HANDLE), text, static_cast<DWORD>(std::strlen(text)), &written, nullptr);
}

[[noreturn]] void Fail(const char* reason, const char* detail = "", UINT code = 3) {
    Say("\n测试出错：");
    Say(reason);
    Say(detail);
    if (g_thrown[0]) {
        Say("\n最后抛出的异常：");
        Say(g_thrown);
    }
    Say("\n");
    TerminateProcess(GetCurrentProcess(), code);
    __assume(0);
}

// 按 x86 的异常描述找到对象里的 std::exception 部分；抛的不是它的子类就返回空。
const std::exception* AsStdException(const EXCEPTION_RECORD& record) {
    struct Type { const void* table; void* spare; char name[1]; };
    struct Catchable { DWORD properties; const Type* type; int member, vbtable, vbase; };
    struct Catchables { int count; const Catchable* items[1]; };
    struct ThrowInfo { DWORD attributes; void* unwind; void* compat; const Catchables* types; };
    const auto* info = reinterpret_cast<const ThrowInfo*>(record.ExceptionInformation[2]);
    const auto* object = reinterpret_cast<const char*>(record.ExceptionInformation[1]);
    if (!info || !object) return nullptr;
    for (int i = 0; i < info->types->count; ++i) {
        const Catchable& item = *info->types->items[i];
        if (std::strcmp(item.type->name, ".?AVexception@std@@") == 0) {
            return reinterpret_cast<const std::exception*>(object + item.member);
        }
    }
    return nullptr;
}

// 每次抛出都记一笔（接得住的也记），出错时才打印。
LONG CALLBACK Remember(EXCEPTION_POINTERS* pointers) {
    const EXCEPTION_RECORD& record = *pointers->ExceptionRecord;
    if (record.ExceptionCode == kCppException && record.NumberParameters >= 3) {
        __try {
            const std::exception* error = AsStdException(record);
            strncpy_s(g_thrown, error ? error->what() : "（不是 std::exception）", _TRUNCATE);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

LONG WINAPI Unhandled(EXCEPTION_POINTERS* pointers) {
    const EXCEPTION_RECORD& record = *pointers->ExceptionRecord;
    char text[64];
    sprintf_s(text, " 0x%08lX，地址 %p", record.ExceptionCode, record.ExceptionAddress);
    Fail("没有处理的异常", text, record.ExceptionCode);
}

// 测试里装的 Debug 版 ELinker.fne 有自己的 C 运行库，下面对本程序的设置管不到它，它的框在这里拦。
int WINAPI BoxW(HWND, LPCWSTR text, LPCWSTR, UINT) {
    char utf8[2048] = "";
    WideCharToMultiByte(CP_UTF8, 0, text ? text : L"", -1, utf8, sizeof(utf8) - 1, nullptr, nullptr);
    Fail("要弹消息框：", utf8);
}

int WINAPI BoxA(HWND, LPCSTR text, LPCSTR, UINT) {
    Fail("要弹消息框：", text ? text : "");
}

#ifdef _DEBUG
// 只写到 stderr 的话，断言之后还会接着跑，所以在这里直接结束。
int ReportHook(int type, char* message, int*) {
    if (type == _CRT_WARN) return FALSE;
    Fail("C 运行库报错：", message);
}
#endif

struct NoDialogs {
    NoDialogs() {
        // 子进程会继承。
        SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
        _set_error_mode(_OUT_TO_STDERR);
        _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
        std::signal(SIGABRT, [](int) { Fail("abort()"); });
        _set_invalid_parameter_handler(
            [](const wchar_t*, const wchar_t*, const wchar_t*, unsigned, uintptr_t) { Fail("C 运行库收到无效参数"); });
        for (const int type : {_CRT_WARN, _CRT_ERROR, _CRT_ASSERT}) {
            static_cast<void>(type);  // Release 里下面两句是空的
            _CrtSetReportMode(type, _CRTDBG_MODE_FILE);
            _CrtSetReportFile(type, _CRTDBG_FILE_STDERR);
        }
#ifdef _DEBUG
        _CrtSetReportHook2(_CRT_RPTHOOK_INSTALL, ReportHook);
#endif
        AddVectoredExceptionHandler(1, Remember);
        SetUnhandledExceptionFilter(Unhandled);

        static auto real_box_w = MessageBoxW;
        static auto real_box_a = MessageBoxA;
        DetourTransactionBegin();
        DetourUpdateThread(GetCurrentThread());
        DetourAttach(reinterpret_cast<void**>(&real_box_w), reinterpret_cast<void*>(BoxW));
        DetourAttach(reinterpret_cast<void**>(&real_box_a), reinterpret_cast<void*>(BoxA));
        DetourTransactionCommit();
    }
} const no_dialogs;

}  // namespace
