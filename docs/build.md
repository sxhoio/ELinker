# 构建和测试

## 环境要求

- Visual Studio 2026，含 C++ 工具集 v145 和 Windows SDK。Ninja 用 VS 自带的，不用另装。
- CMake 3.25 以上，在 PATH 中。
- 易语言安装目录里的支持库 SDK（`sdk\cpp\elib`，需要其中的 `lib2.h`、`lang.h` 和 `PublicIDEFunctions.h`）。

只支持 Win32 / x86，C++ 运行库静态链接，UCRT 用系统自带的（见“体积”）。第三方库的源码在 `third_party\`，版本和许可证见 `docs/dependencies.md`。

### 官方 SDK 头文件

SDK 的声明只授权“用作开发易语言支持库”，没有说明能否再分发，所以头文件不进仓库，配置时从安装目录读取。

配置时通过 `-SdkDir` 参数或环境变量 `ELINKER_SDK_DIR` 指定路径。路径会记在构建目录的 CMake 缓存里，之后不用重复指定。

`lib2.h` 有几处不合法的默认参数，C++20 编译器会报错。CMake 会去掉它们，把副本写到 `build\<配置>\sdk\include`，不改动安装目录里的原文件。代码里统一包含 `sdk\epl_sdk.h`。

## 体积

`ELinker.fne` 不能超过 1 MB。为此做了这几项，改 `CMakeLists.txt` 时不要丢掉：

- UCRT 用系统自带的 `ucrtbase.dll`（链接时用 `ucrt.lib` 换掉 `libucrt.lib`），省约 190 KB。`vcruntime` 和 C++ 标准库仍然静态链接，用户不用装运行库。Windows 10 以上自带 UCRT；Windows 7 / 8.1 要装过系统更新 KB2999226。
- `/GR-` 和 `_HAS_STATIC_RTTI=0`，省约 65 KB。所以代码里不能用 `typeid`、`dynamic_cast` 和 `std::function::target`。
- `_USE_STD_VECTOR_ALGORITHMS=0`，不链接标准库的向量化算法，省约 27 KB。8 MB 文本上实测：子串查找 0.38 → 0.66 毫秒，反向查找 0.09 → 1.5 毫秒，数换行 0.08 → 3 毫秒。
- 读写整个文件用 `app_data.h` 里的 `ReadFileBytes`、`WriteFileBytes`，不用 `<fstream>`。
- `memcmp` 用系统 `ntdll.dll` 的，省约 7 KB，也比静态运行库的快。导入库由 `src\ntdll_memcmp.def` 生成，只列这一个函数。
- CivetWeb 定义 `ELINKER_CALLBACK_ONLY` 和 `NO_CACHING`，认证、文件服务、SSI、访问日志不链接进来，省约 19 KB。见 `docs\dependencies.md`。

写代码时（每一项都是实测过的）：

- 读写工程的工具用 `tool_support.h` 的 `WorkspaceTool` 静态表，参数 Schema 直接写 JSON 原文。用初始化列表拼 `Tool` 和 Schema，每个工具多占 1 到 2 KB。
- 解析 JSON 用 `arguments.h` 的 `ParseJson`。`nlohmann::json::parse` 会多链接一套带回调的解析器，约 6 KB。
- 拼结果对象用 `JsonObject({{键, 值}, ...})`，不直接写 `json x = {{键, 值}, ...}`，每一项少几十到一百字节。
- 只在调用期间使用的回调参数用 `FunctionRef`（`function_ref.h`），不用 `std::function` 或模板参数。大函数做成模板，每个实例都要重复一遍代码和异常处理表。
- 不用浮点版的 `std::from_chars` 和 `std::to_chars`：用 `strtod` 和 `snprintf`。整数版的 `from_chars` 可以用。
- 几个、几十个元素的排序不值得引入 `std::ranges::stable_sort`（每种类型约 2 KB），用插入排序或逐次取最小。
- 一个文件里抛错的地方很多时，集中到一个 `__declspec(noinline)` 的函数里抛（`external_code.cpp` 的 `Fail`）。
- 不用 `json::parse`、`value()`：分别用 `ParseJson` 和自己的取字段函数。只要排序后的前几十项时，逐个插进有序小表（`commands.cpp` 的 `Best`）。

查什么占地方：链接时加 `/MAP`，看里面各段和各符号的大小。

## 编译和测试

一条命令完成配置、编译、测试：

```powershell
.\scripts\build.ps1                          # Debug
.\scripts\build.ps1 -Config Release          # Release
.\scripts\build.ps1 -Config Release -NoTest  # 只编译，平时改代码用
.\scripts\build.ps1 -Config Release -Clean   # 先删除构建目录
.\scripts\build.ps1 -SdkDir 'E:\e\sdk\cpp\elib'
```

编译和测试用低于正常的优先级，最多同时编译 4 个文件。编译和链接警告都按错误处理。Release 按最小体积优化，并去掉没用到的代码。

编译过后只想重跑测试：

```powershell
ctest --test-dir build\debug --output-on-failure
```

## 产物

| 路径 | 内容 |
| --- | --- |
| `build\debug\ELinker.fne`、`build\release\ELinker.fne` | 支持库 |
| `build\<配置>\core_test.exe` | 测试协议、HTTP、端口、主线程派发，不需要 `.fne` |
| `build\<配置>\lib_info_test.exe` | 测试支持库信息，参数是 `.fne` 的路径 |
| `build\<配置>\plugin_test.exe` | 扮演 IDE 加载 `.fne`，走完整个生命周期，参数是 `.fne` 的路径 |
| `build\<配置>\compile_commands.json` | 编译数据库，clangd 用 `build\debug` 里的这份 |

构建脚本不会把产物复制到易语言的 `lib` 目录。

这些测试不需要 IDE，会用到 19300 起的端口，设置和日志写在临时目录。

## clangd

先编译一次 Debug，再检查单个文件：

```powershell
clangd --check=src\lib_info.cpp
```
