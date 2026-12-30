cmake_minimum_required(VERSION 3.25)
project(ELinker LANGUAGES C CXX)

# 易语言 IDE 是 32 位进程，只能加载 x86 支持库。
if(NOT MSVC OR MSVC_TOOLSET_VERSION LESS 143 OR NOT CMAKE_SIZEOF_VOID_P EQUAL 4)
    message(FATAL_ERROR "只支持 MSVC v143+（VS 2022/2026）的 x86 目标，请用 scripts/build.ps1 构建。")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

# Release 优先减小体积，并去掉没用到的代码。
set(CMAKE_C_FLAGS_RELEASE "/O1 /Gw /DNDEBUG")
set(CMAKE_CXX_FLAGS_RELEASE "/O1 /Gw /DNDEBUG")
# 全程序优化让改一行也要重新优化、链接一遍。开发预设 dev 关掉它；发布和量体积用 release。
option(ELINKER_LTO "Release 构建开全程序优化" ON)
set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELEASE ${ELINKER_LTO})
add_link_options($<$<CONFIG:Release>:/OPT:REF> $<$<CONFIG:Release>:/OPT:ICF>)

# 下面三项是为了减小体积，说明见 docs/build.md。必须对所有目标生效，所以放在第三方库之前。
# 不用 RTTI：代码里没有 typeid 和 dynamic_cast，std::function 也不需要报告自己装的是什么类型。
add_compile_options($<$<COMPILE_LANGUAGE:CXX>:/GR->)
add_compile_definitions(_HAS_STATIC_RTTI=0)
# 标准库的向量化查找算法占约 27 KB，关掉后在几 MB 的文本上只慢几毫秒以内。
add_compile_definitions(_USE_STD_VECTOR_ALGORITHMS=0)
# C 运行库里通用的部分（UCRT）用系统自带的 ucrtbase.dll，C++ 运行库仍然静态链接，不需要安装任何运行库。
add_link_options("$<$<CONFIG:Release>:/NODEFAULTLIB:libucrt.lib;/DEFAULTLIB:ucrt.lib>")

add_subdirectory(third_party)

add_compile_options(/utf-8 /W4 /WX)
add_compile_definitions(NOMINMAX)
add_link_options(/WX)

add_subdirectory(sdk)

# 除支持库入口以外的全部代码，插件和测试共用。
add_library(core STATIC
    src/app_data.cpp
    src/arguments.cpp
    src/background.cpp
    src/code_tools.cpp
    src/command_tool.cpp
    src/compile/compile.cpp
    src/compile/diagnostics.cpp
    src/compile/ide_run.cpp
    src/compile/link_actions.cpp
    src/compile/linker.cpp
    src/compile/output_file.cpp
    src/compile/prompts.cpp
    src/compile_job.cpp
    src/compile_tool.cpp
    src/debug_output.cpp
    src/debug_tool.cpp
    src/export_files.cpp
    src/export_text.cpp
    src/export_tool.cpp
    src/file_id.cpp
    src/form_tool.cpp
    src/form_tool_edit.cpp
    src/form_tool_text.cpp
    src/form_tool_workspace.cpp
    src/hash.cpp
    src/http_server.cpp
    src/ide.cpp
    src/ide/code_text.cpp
    src/ide/commands.cpp
    src/ide/debug_run.cpp
    src/ide/entries.cpp
    src/ide/form_edit.cpp
    src/ide/form_format.cpp
    src/ide/form_plan.cpp
    src/ide/form_properties.cpp
    src/ide/form_reader.cpp
    src/ide/form_units.cpp
    src/ide/form_values.cpp
    src/ide/gbk.cpp
    src/ide/guard.cpp
    src/ide/ide_version.cpp
    src/ide/modules.cpp
    src/ide/output_hook.cpp
    src/ide/page_manager.cpp
    src/ide/page_writer.cpp
    src/ide/project.cpp
    src/ide/project_save.cpp
    src/ide/record_format.cpp
    src/ide/record_store.cpp
    src/ide/recovery.cpp
    src/ide/rename.cpp
    src/ide/workspace.cpp
    src/ide/workspace_forms.cpp
    src/ide/workspace_pages.cpp
    src/ide/workspace_records.cpp
    src/ide/workspace_rename.cpp
    src/ide/workspace_save.cpp
    src/ide_info.cpp
    src/ide_title.cpp
    src/instances.cpp
    src/line_diff.cpp
    src/line_regex.cpp
    src/local_http.cpp
    src/main_thread.cpp
    src/mcp.cpp
    src/mcp_service.cpp
    src/module_tool.cpp
    src/page_tool.cpp
    src/project_router.cpp
    src/quiet_trees.cpp
    src/record_tool.cpp
    src/save_tool.cpp
    src/settings_page.cpp
    src/settings_tab.cpp
    src/shared_port.cpp
    src/text.cpp
    src/theme.cpp
    src/tool_support.cpp
    src/tools.cpp
    src/updater.cpp)
target_include_directories(core PUBLIC src)
# 要直接编进用到 core 的每个程序，原因见文件开头。
target_sources(core INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/src/old_windows.cpp")
target_link_libraries(core PUBLIC epl_sdk json civetweb PRIVATE bcrypt comctl32 detours imm32 uxtheme)

add_library(ELinker MODULE
    src/ELinker.def
    src/lib_info.cpp
    src/plugin.cpp)
set_target_properties(ELinker PROPERTIES SUFFIX ".fne")
# memcmp 用系统 ntdll.dll 的，省约 7 KB。导入库只列这一个函数：直接链接 ntdll.lib 的话，
# 其他同名的 C 函数也会换成它的版本。要排在默认库前面才会生效。
set(memcmp_lib "${CMAKE_CURRENT_BINARY_DIR}/ntdll_memcmp.lib")
execute_process(COMMAND "${CMAKE_AR}" /nologo /machine:x86 "/def:${CMAKE_CURRENT_SOURCE_DIR}/src/ntdll_memcmp.def"
                        "/out:${memcmp_lib}" COMMAND_ERROR_IS_FATAL ANY OUTPUT_QUIET)
target_link_libraries(ELinker PRIVATE core "$<$<CONFIG:Release>:${memcmp_lib}>")

enable_testing()

add_executable(core_test
    tests/core_test.cpp
    tests/http_test.cpp
    tests/mcp_test.cpp)
target_link_libraries(core_test PRIVATE core detours)
add_test(NAME core COMMAND core_test)

# 几个进程共用一个端口，互相转发请求。
foreach(name shared_port project_router)
    add_executable(${name}_test tests/${name}_test.cpp)
    target_link_libraries(${name}_test PRIVATE core detours)  # 拦住系统函数，装成某一步很慢的电脑
    add_test(NAME ${name} COMMAND ${name}_test)
endforeach()

foreach(name code_text command_tool compile_tool debug_output entries export form_tool form_units line_diff line_regex module_tool page_tool record_tool recovery save_tool)
    add_executable(${name}_test tests/${name}_test.cpp)
    target_link_libraries(${name}_test PRIVATE core)
    add_test(NAME ${name} COMMAND ${name}_test)
endforeach()

# 这两个测试要拦住系统函数，装成没有这些功能的旧系统。
target_link_libraries(line_regex_test PRIVATE detours)
add_test(NAME line_regex_without_icu COMMAND line_regex_test --no-icu)

# 源码里写死的主程序地址，在别的版本的换算表里都要有。
add_executable(ide_version_test tests/ide_version_test.cpp)
target_link_libraries(ide_version_test PRIVATE core)
add_test(NAME ide_version COMMAND ide_version_test "${CMAKE_SOURCE_DIR}/src")

# 工具清单、参数和 AI 用法说明要和文档一致。
add_executable(tools_list_test tests/tools_list_test.cpp)
target_link_libraries(tools_list_test PRIVATE core)
add_test(NAME tools_list COMMAND tools_list_test "${CMAKE_SOURCE_DIR}/docs")

add_executable(lib_info_test tests/lib_info_test.cpp)
target_link_libraries(lib_info_test PRIVATE epl_sdk)
add_test(NAME lib_info COMMAND lib_info_test "$<TARGET_FILE:ELinker>")

# 导入表里不能有 Windows 7 没有的函数。只查要发布的构建：Debug 用另一种运行库，dev 不开全程序优化，多链进一些没用到的导入。
if(CMAKE_BUILD_TYPE STREQUAL "Release" AND ELINKER_LTO)
    add_executable(imports_test tests/imports_test.cpp)
    add_test(NAME imports COMMAND imports_test "$<TARGET_FILE:ELinker>" "${CMAKE_SOURCE_DIR}/tests/allowed_imports.txt")
endif()

# 检查更新只用假的网络和本机的假服务器，不访问外网。
add_executable(updater_test tests/updater_test.cpp)
target_link_libraries(updater_test PRIVATE core)
add_test(NAME updater COMMAND updater_test "$<TARGET_FILE:ELinker>")

add_executable(plugin_test tests/plugin_test.cpp)
target_link_libraries(plugin_test PRIVATE epl_sdk json civetweb comctl32 detours shell32)
add_test(NAME plugin COMMAND plugin_test "$<TARGET_FILE:ELinker>")

# 这几个大半时间在等超时和子进程，各用各的端口段，可以同时跑。
set_tests_properties(core compile_tool plugin project_router shared_port PROPERTIES TIMEOUT 240)

# 测试出错只写 stderr、失败退出，不弹框。放在所有测试目标之后，新加的测试自动带上。
get_property(targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
foreach(target IN LISTS targets)
    get_target_property(type ${target} TYPE)
    if(type STREQUAL "EXECUTABLE")
        target_sources(${target} PRIVATE tests/no_dialogs.cpp)
        target_link_libraries(${target} PRIVATE detours)
    endif()
endforeach()

