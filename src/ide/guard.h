#pragma once

#include <windows.h>

// 执行 work，拦住里面发生的一切错误：IDE 抛出的 C++ 异常，以及访问违规这类系统异常。
// 返回 0 表示正常结束，否则是异常码。
namespace guard {

// IDE（MFC）抛出的 C++ 异常。它是 IDE 自己的报错方式，沿途的对象都已正常析构。
inline constexpr DWORD kCppException = 0xE06D7363;

DWORD Run(void (*work)(void*), void* context);

template <class Work>
DWORD Run(Work work) {
    return Run([](void* context) { (*static_cast<Work*>(context))(); }, &work);
}

}  // namespace guard
