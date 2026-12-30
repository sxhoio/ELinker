# 构建与测试

## 环境要求

- **Visual Studio 2022 / 2026**（含 C++ x86 工具集 v143+ 与 Windows SDK；复用内置 Ninja）。
- **CMake 3.25+**（在 `PATH` 中）。
- **易语言支持库 SDK**（易语言目录下的 `sdk\cpp\elib`，需 `lib2.h`、`lang.h`、`PublicIDEFunctions.h`）。

仅支持 Win32 / x86；第三方库位于 `third_party\`，详见 [依赖与开源组件](dependencies.md)。

> 官方 SDK 仅授权用于开发易语言支持库，不随仓库分发。首次配置通过 `-SdkDir` 或环境变量 `ELINKER_SDK_DIR` 指定路径（会写入 CMake 缓存）。CMake 会自动修正 `lib2.h` 在 C++20 下的默认参数报错，将副本输出至 `build\<配置>\sdk\include`，不修改原文件；源码统一包含 `sdk\epl_sdk.h`。

## 构建与测试

```powershell
.\scripts\build.ps1                                 # Debug 配置 + 编译 + 测试
.\scripts\build.ps1 -Config Release                 # Release 配置 + 编译 + 测试
.\scripts\build.ps1 -Config Dev -NoTest             # 日常改代码：只编 ELinker.fne，改一行几秒
.\scripts\build.ps1 -Config Dev -NoTest -Target ELinker,core_test   # 顺带编一个测试
.\scripts\build.ps1 -Config Release -NoTest         # 只编发布版的 ELinker.fne
.\scripts\build.ps1 -Config Release -Clean          # 清理后重新构建
.\scripts\build.ps1 -SdkDir "E:\e\sdk\cpp\elib"     # 首次指定 SDK 路径
```

`Dev` 和 `Release` 只差全程序优化，产物在 `build\dev`，可以装进 IDE 试用，但发布和量体积只用 `Release`（导入表检查 `imports` 也只在它里面跑）。脚本记着上次的配置和 `vcvars32.bat` 的结果（`build\vcvars*.json`），工具集、Visual Studio、Windows SDK 或预设变了会自动重来。

全套单元测试同时跑，约 50 秒。测试程序出错（断言、`abort()`、没接住的异常、访问违规、要弹消息框）只写 stderr 并以失败退出，不弹框，见 `tests\no_dialogs.cpp`。

构建脚本以低于正常优先级运行（最多 16 并发），编译和链接警告均视为错误，且不会自动复制到易语言 `lib` 目录。

仅重跑单元测试（无需启动 IDE；每个测试进程用 20000～30000 里自己的一段端口，不碰正在运行的 IDE，数据写入临时目录）：

```powershell
ctest --test-dir build\debug --output-on-failure
```

改了 `src\ide\ide_version.cpp`（5.93 的地址表）以后，用真的 `e.exe` 逐处核对，不用打开 IDE：

```powershell
build\debug\ide_version_test.exe src "C:\易语言5.93\e.exe"
```

使用 clangd 检查单个源文件（需先编译一次 Debug 生成编译数据库）：

```powershell
clangd --check=src\lib_info.cpp
```

## 产物说明

| 路径 | 说明 |
| --- | --- |
| `build\<配置>\ELinker.fne` | 支持库插件主体 |
| `build\<配置>\core_test.exe` | 协议、HTTP、端口与主线程派发测试（不依赖 `.fne`） |
| `build\<配置>\lib_info_test.exe` | 支持库信息测试（参数为 `.fne` 路径） |
| `build\<配置>\plugin_test.exe` | 模拟 IDE 完整生命周期测试（参数为 `.fne` 路径） |
| `build\<配置>\compile_commands.json` | 编译数据库（clangd 读取 `build\debug` 下版本） |

## 自动发布（GitHub Actions）

仓库内置 [.github/workflows/release.yml](../.github/workflows/release.yml)，运行在 GitHub 官方 `windows-latest` 托管 Runner（64 位 Windows 上调用 `vcvars32.bat` 编译 32 位 x86，无需自建机器）。

**首次配置 Secret（仅需一次）**

由于官方 SDK 头文件不进仓库，需将本机易语言目录下的 `lib2.h`、`lang.h`、`PublicIDEFunctions.h` 打包并 Base64 编码，写入 GitHub 仓库的 `Settings → Secrets and variables → Actions → ELINKER_SDK_ZIP_B64`：

```powershell
$sdk = 'C:\易语言目录\sdk\cpp\elib'
$zip = Join-Path $env:TEMP 'epl-sdk.zip'
Compress-Archive -Path "$sdk\lib2.h","$sdk\lang.h","$sdk\PublicIDEFunctions.h" -DestinationPath $zip -Force
[Convert]::ToBase64String([IO.File]::ReadAllBytes($zip)) | Set-Clipboard
Remove-Item $zip -Force
```

执行后 Base64 内容已在剪贴板中，直接粘贴为 `ELINKER_SDK_ZIP_B64` 即可。工作流仅在构建期间将其解压到临时目录，结束后自动清理，不会随 Release 分发。

**触发发布**

- **打标签自动发布**：确认 `src\version.h` 版本号与标签一致后，推送 `v*` 标签（如 `git tag v1.5 && git push github v1.5`），Runner 会自动编译 Release、运行全部单元测试、并创建 GitHub Release 上传 `ELinker.fne`、`ELinker-v1.5-win32.zip`（含插件、安装脚本、文档与第三方许可）和 `SHA256SUMS.txt`。
- **手动触发**：在 GitHub Actions 页面运行 `Release` 工作流，可留空标签仅测试构建并产出 Artifact，或指定标签创建草稿 Release。

本地单独打包产物可运行 `.\scripts\package_release.ps1`。

## 体积控制

修改 `CMakeLists.txt` 或新增代码时请保留以下约束（查体积分布可在链接时加 `/MAP`）：

**构建配置**
- **UCRT 动态链接**：使用系统 `ucrtbase.dll`（`ucrt.lib` 替换 `libucrt.lib`，省 ~190 KB），`vcruntime` 与 C++ 标准库仍静态链接；Win10+ 自带 UCRT，更早的系统需安装 KB2999226。
- **导入表检查**：Release 单元测试 `imports` 会核对 `ELinker.fne` 的导入表，出现 `tests/allowed_imports.txt` 以外的函数即失败。新增函数前先确认 Windows 7 SP1 就有。
- **关闭 RTTI**：`/GR-` 与 `_HAS_STATIC_RTTI=0`（省 ~65 KB），勿使用 `typeid`、`dynamic_cast`、`std::function::target`。
- **禁用向量化标准库算法**：`_USE_STD_VECTOR_ALGORITHMS=0`（省 ~27 KB）。
- **精简运行时与依赖**：`memcmp` 经 `src\ntdll_memcmp.def` 链接 `ntdll.dll`（省 ~7 KB）；CivetWeb 启用 `ELINKER_CALLBACK_ONLY` 与 `NO_CACHING`（省 ~19 KB）；整文件读写用 `app_data.h` 而非 `<fstream>`。

**编码约定**
- 工具注册使用 `tool_support.h` 的 `WorkspaceTool` 静态表与原始 JSON Schema（每工具省 1～2 KB）。
- JSON 解析用 `arguments.h` 的 `ParseJson`（避免 `nlohmann::json::parse` 多链 ~6 KB）；构造对象用 `JsonObject(...)`，读取字段用自定义辅助函数而非 `value()`。
- 短生命周期回调用 `FunctionRef`（`function_ref.h`），避免 `std::function` 或大型模板膨胀。
- 浮点转换用 `strtod` / `snprintf`（勿用浮点版 `from_chars` / `to_chars`）；小规模排序用插入排序或有序小表（勿引 `std::ranges::stable_sort`）；同文件高频抛错集中到 `__declspec(noinline)` 辅助函数。
