#include "ide/guard.h"

#include <malloc.h>

namespace guard {

DWORD Run(void (*work)(void*), void* context) {
    DWORD code = 0;
    __try {
        work(context);
    } __except (code = GetExceptionCode(),
                // 严重级别不是“错误”的要放过：调试输出、线程命名、断点都靠异常通知调试器。
                code >= 0xC0000000 ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        if (code == EXCEPTION_STACK_OVERFLOW) {
            _resetstkoflw();
        }
        return code;
    }
    return 0;
}

void Finally(void (*work)(void*), void* context, void (*last)(void*), void* last_context) {
    __try {
        work(context);
    } __finally {
        last(last_context);
    }
}

}  // namespace guard
