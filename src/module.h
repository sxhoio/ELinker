#pragma once

#include <windows.h>

extern "C" IMAGE_DOS_HEADER __ImageBase;

// 插件自己的模块句柄。插件会被卸载再载入，窗口类必须注册在它名下。
inline HINSTANCE ThisModule() {
    return reinterpret_cast<HINSTANCE>(&__ImageBase);
}

// 让插件一直留在进程里。挂住 IDE 的函数以后要调用：取消勾选插件时 IDE 会释放它，挂钩就指向没有了的代码。
inline void KeepLoaded() {
    HMODULE module;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                       reinterpret_cast<LPCWSTR>(ThisModule()), &module);
}
