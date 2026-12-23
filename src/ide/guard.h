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

// 执行 work，不管正常结束还是中途出错，都接着执行 last，错误继续往外传。
// 访问违规这类系统异常经过时，C++ 的析构函数和 catch 都不会执行，所以在 Run 里面临时改动 IDE 的数据时，要用它来恢复。
void Finally(void (*work)(void*), void* context, void (*last)(void*), void* last_context);

template <class Work, class Last>
void Finally(Work work, Last last) {
    Finally([](void* context) { (*static_cast<Work*>(context))(); }, &work, [](void* context) { (*static_cast<Last*>(context))(); }, &last);
}

}  // namespace guard
