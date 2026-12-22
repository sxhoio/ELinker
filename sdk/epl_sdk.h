// 引入官方支持库 SDK。项目里一律包含本文件，不要直接包含 lib2.h。
#pragma once

// 支持库接口里的字符串都是 ANSI（GBK），定义 UNICODE 会让 LPTSTR 变成宽字符。
#ifdef UNICODE
#error "易语言支持库接口要求不定义 UNICODE"
#endif

// lib2.h 自己不包含它依赖的系统头文件。
#include <windows.h>
#include <oaidl.h>
#include <tchar.h>

#include <lang.h>
#include <lib2.h>
#include <PublicIDEFunctions.h>

// IDE 按固定布局读取这个结构：36 个 4 字节成员。
static_assert(sizeof(LIB_INFO) == 144);
