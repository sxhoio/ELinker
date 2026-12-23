// 让插件在 Windows 7 上能加载。
//
// 新版标准库直接导入了两个 Windows 8 才有的函数。导入表里有它们，Windows 7 就不肯加载整个插件，
// 不管代码有没有走到那里。这里自己定义这两个导入符号，标准库里的调用就落到下面的实现上，
// 导入表里不再有它们。两个实现都是旧版标准库原来的做法，在新系统上效果也一样。
//
// 这个文件要直接编进每个程序，不能放进静态库：放进库里，链接器会先找到系统的导入库。
// 导入表有没有混进别的新函数，由 tests/imports_test.cpp 检查。
#include <windows.h>

namespace {

HANDLE WINAPI OpenByCreateFile(LPCWSTR name, DWORD access, DWORD share, DWORD creation,
                               LPCREATEFILE2_EXTENDED_PARAMETERS extra) {
    if (!extra) {
        return CreateFileW(name, access, share, nullptr, creation, 0, nullptr);
    }
    return CreateFileW(name, access, share, extra->lpSecurityAttributes, creation,
                       extra->dwFileAttributes | extra->dwFileFlags | extra->dwSecurityQosFlags, extra->hTemplateFile);
}

// 精度从不到 1 微秒变成 1 到 16 毫秒。标准库只在取当前日期时间时用它，计时用的是另一个函数。
void WINAPI GetTime(LPFILETIME time) {
    GetSystemTimeAsFileTime(time);
}

}  // namespace

#pragma warning(disable : 4483)  // 符号名里有 @，只能这样写
extern "C" const decltype(&CreateFile2) __identifier("_imp__CreateFile2@20") = OpenByCreateFile;
extern "C" const decltype(&GetSystemTimePreciseAsFileTime)
    __identifier("_imp__GetSystemTimePreciseAsFileTime@4") = GetTime;
