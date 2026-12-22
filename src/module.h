#pragma once

#include <windows.h>

extern "C" IMAGE_DOS_HEADER __ImageBase;

// 插件自己的模块句柄。插件会被卸载再载入，窗口类必须注册在它名下。
inline HINSTANCE ThisModule() {
    return reinterpret_cast<HINSTANCE>(&__ImageBase);
}
