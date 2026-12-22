# 官方支持库 SDK 的头文件没有明确允许再分发，所以不放进仓库，配置时从易语言安装目录读取。
if(DEFINED ENV{ELINKER_SDK_DIR})
    set(default_sdk_dir "$ENV{ELINKER_SDK_DIR}")
else()
    set(default_sdk_dir "")
endif()
set(ELINKER_SDK_DIR "${default_sdk_dir}" CACHE PATH "易语言支持库 SDK 中 lib2.h 所在的目录")

foreach(header lib2.h lang.h PublicIDEFunctions.h)
    if(NOT EXISTS "${ELINKER_SDK_DIR}/${header}")
        message(FATAL_ERROR "找不到 ${ELINKER_SDK_DIR}/${header}，请把 ELINKER_SDK_DIR 设为易语言目录下的 sdk/cpp/elib。")
    endif()
endforeach()

# lib2.h 给函数指针 typedef 写了默认参数，这不是合法的 C++，MSVC（C2383）和 clang 都会报错。
# 只去掉这些默认参数，结果写到构建目录。
# 不要改用定义 __GCC_ 的办法：它会同时关掉 MDATA_INF 的 1 字节对齐，和 IDE 的内存布局不一致。
set(generated_dir "${CMAKE_CURRENT_BINARY_DIR}/include")
file(READ "${ELINKER_SDK_DIR}/lib2.h" lib2)
string(REPLACE "DWORD dwParam1 = 0, DWORD dwParam2 = 0" "DWORD dwParam1, DWORD dwParam2" lib2 "${lib2}")
string(REPLACE "HWND hDesignWnd = 0, BOOL blInDesignMode = FALSE" "HWND hDesignWnd, BOOL blInDesignMode" lib2 "${lib2}")
string(REPLACE "BOOL* pblModified = NULL, LPVOID pResultExtraData = NULL" "BOOL* pblModified, LPVOID pResultExtraData" lib2 "${lib2}")
string(REPLACE "LPTSTR* ppszTipText = NULL" "LPTSTR* ppszTipText" lib2 "${lib2}")
file(WRITE "${generated_dir}/lib2.h" "${lib2}")
file(COPY "${ELINKER_SDK_DIR}/lang.h" "${ELINKER_SDK_DIR}/PublicIDEFunctions.h" DESTINATION "${generated_dir}")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${ELINKER_SDK_DIR}/lib2.h" "${ELINKER_SDK_DIR}/lang.h" "${ELINKER_SDK_DIR}/PublicIDEFunctions.h")

add_library(epl_sdk INTERFACE)
target_include_directories(epl_sdk INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}")
# SYSTEM 让官方头文件自身的警告不计入本项目。
target_include_directories(epl_sdk SYSTEM INTERFACE "${generated_dir}")
