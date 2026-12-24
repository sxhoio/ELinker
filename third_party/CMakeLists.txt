# 第三方源码的版本、来源和许可证见 docs/dependencies.md。除了 civetweb/elinker.patch 里的改动，都和原版一致。

add_library(json INTERFACE)
target_include_directories(json SYSTEM INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}")

add_library(civetweb STATIC civetweb/src/civetweb.c)
target_include_directories(civetweb SYSTEM PUBLIC civetweb/include)
# 只要最基本的 HTTP 服务。
# NO_THREAD_NAME：设置线程名靠抛异常实现，不在 IDE 进程里这么做。
# NO_CACHING、ELINKER_CALLBACK_ONLY（见 elinker.patch）：去掉用不到的代码。
# SOCKET_TIMEOUT_QUANTUM：默认每 2 秒唤醒一次检查要不要停止。停止时它会关闭一个通知套接字，
# 等待会立即返回，所以不需要定期检查；设成最大值，空闲时就完全不占 CPU。
target_compile_definitions(civetweb PRIVATE NO_SSL NO_CGI NO_FILES NO_CACHING NO_THREAD_NAME ELINKER_CALLBACK_ONLY
                           SOCKET_TIMEOUT_QUANTUM=0x7fffffff)
target_compile_options(civetweb PRIVATE /W0)
target_link_libraries(civetweb PUBLIC ws2_32 mswsock)

# 编译期间接管 IDE 的输出和提示框要用它挂钩。
add_library(detours STATIC detours/detours.cpp detours/disasm.cpp detours/modules.cpp)
target_include_directories(detours SYSTEM PUBLIC detours)
target_compile_options(detours PRIVATE /W0)
