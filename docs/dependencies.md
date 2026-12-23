# 依赖清单

查证日期：2026-12-22。本地留档未进版本库，仅下载保存核对。
“建议”针对 ELinker：直接用 / 可选 / 不用。“SHA-256”列对应“本地保存路径”列的文件（校验时记录的相对路径）。

## 主表

| 名称 | 版本 | 用途 | 许可证 | 开源 | 本地保存路径 | SHA-256 | 建议与理由 |
| --- | --- | --- | --- | --- | --- | --- | --- |
| Microsoft Detours（与参考仓库一致） | main 提交 `f9204902` | 挂钩 | MIT | 是 | `detours\Detours-f9204902.zip` | `1fee3fa5101a5cb7d52fca9cd175495df297ee5b06dcfff5858ab3795cf98095` | 直接用：x86 挂钩成熟，参考实现已在用 |
| Microsoft Detours（官方最新发布） | v4.0.1（2018-04） | 同上 | MIT | 是 | `detours\Detours-4.0.1.zip` | `5ab84eb08fb9befeb16ffd04ca283731b1e0e1e53b1947ce7868d4b9654e43fc` | 可选：唯一正式发布，但比参考仓库用的代码旧 |
| nlohmann/json | 3.11.3（最新 3.12.0，未下载） | JSON | MIT | 是 | `nlohmann-json\json.hpp` | `9bea4c8066ef4a1c206b2be5a36302f8926f7fdc6087af5d20b417d0cf103ea6` | 直接用：单头文件，在 `third_party\nlohmann` |
| WebView2 SDK（NuGet `Microsoft.Web.WebView2`） | 1.0.3856.49（最新稳定版 1.0.4402.50，未下载） | 内嵌网页界面 | BSD-3 风格（包内 `LICENSE.txt`） | 否（二进制 SDK，可再分发） | `webview2\microsoft.web.webview2.1.0.3856.49.nupkg` | `bc0f76eb911b569838dc4aa8f8d325269b966bedb592863d26211aef3a099f1a` | 可选：只有做网页界面才需要 |
| CivetWeb | 主分支提交 `3309a6ca`（2026-04-19） | 本机 HTTP 服务 | MIT | 是 | `civetweb\civetweb-3309a6ca.zip` | `1c998050505477e583164675fcbdc6741dade1653fc538a6561c3efe4a9e5861` | 直接用：支持 32 位 Windows，独占端口，能干净停止。源码在 `third_party\civetweb`，带一个小补丁（见下） |
| e-packager 发布包 | v1.2.32 | `.e` 与文本互转、编译 | MIT | 是 | `e-packager\e-packager-v1.2.32-windows-win32.zip` | `6fcc12d4165065843a5f7f50c62051a952b52676db3d492f9732c612778cd1a8` | 可选：独立进程调用；要固定版本，不要像 AutoLinker 那样自动取最新版 |
| e-packager 源码 | v1.2.32（`0e79efd`） | 同上 | MIT（含例外，见下） | 是 | `e-packager\e-packager-1.2.32-source.zip` | `b74732b4e6c04376c8d37438fccd4e9f21618d729c2d7b8d5f8036628798d8be` | 可选：查实现、需要时自行编译 |
| Tailwind CSS（npm） | 3.4.17 | 生成设置页样式 | MIT | 是 | 不下载 | — | 可选：只在构建期生成 CSS |
| Preline（npm） | 3.2.3 | 下拉框脚本，内联进设置页 | MIT + Preline UI Fair Use License | 源码公开，附加限制 | 不下载 | — | 不用：附加条款禁止做竞品并要求署名，下拉框可自己写 |
| 易语言支持库 SDK 头文件（`elib\`） | 参考仓库改版 / IDE 5.95 `sdk\` | 支持库接口 | 专有，限定用途授权 | 否 | 不另存 | — | 可选：仅按“开发支持库”用途使用，不进公开仓库（见下） |
| EideCore.exe | 5.6.0 | 独立编译核心 | 闭源，含从易语言提取的机器码 | 否 | 不另存 | — | 不用 |
| BlackMoonModernCore | 运行时下载最新版 | e-packager 黑月语义编译的核心库 | BSD-3-Clause（GitHub 标注） | 是 | 不下载 | — | 可选：仅用到黑月编译时；要固定版本 |
| 黑月编译插件 `BlackMoon.fne` / 传统工具链 | 用户自装 | AutoLinker 黑月编译 | 未见明确授权 | 拿不准 | 不下载 | — | 不用：不随我们分发，用户装了再说 |
| 易语言本体（`e.exe`、`el.exe`、`krnln_static.lib`、各支持库） | 用户自装（5.95） | 宿主与链接输入 | 商业软件 | 否 | 不另存 | — | 直接用：运行前提，不分发 |
| WebView2 Runtime | 系统自带或用户安装 | 网页界面运行时 | 微软专有 | 否 | 不下载 | — | 可选：缺失时需有原生回退（AutoLinker 有） |
| Windows 自带组件（`powershell.exe`、`explorer.exe`、WinINet、WinHTTP、BCrypt、Winsock、comctl32 等） | 系统 | 解压、执行命令、网络、哈希 | 随 Windows | 否 | 无需保存 | — | 直接用 |
| VS 静态 MFC / CRT | v145 | C++ 运行库 | Visual Studio 许可条款 | 否 | 随 VS | — | 可选：AutoLinker 用静态 MFC；ELinker 尽量不用 MFC |
| GameAnalytics | 在线服务 | 遥测 | 服务条款 | 否 | 仅记录 | — | 不用：不收集用户数据 |
| Tavily | 在线 API | 联网搜索 | 服务条款，需 Key | 否 | 仅记录 | — | 不用：外部 Agent 自带搜索 |
| 大模型 API（OpenAI、Claude、Gemini、DeepSeek 等及转发平台） | 在线服务 | 内置 AI 聊天 | 服务条款，需 Key | 否 | 仅记录 | — | 可选：仅当做内置聊天 |
| GitHub Releases API | 在线服务 | 检查更新、下载 e-packager | 服务条款 | 否 | 仅记录 | — | 不用：固定版本，随本地副本分发 |

e-packager 自身还可能联网：从 GitHub 下载 BlackMoonModernCore；经确认后从 `aka.ms` 下载安装 VS Build Tools；`self-update` 命令自更新。

## 候选项目（只查资料，未下载）

| 项目 | 最新版本 | 许可证 | 32 位 Windows | 说明与来源 |
| --- | --- | --- | --- | --- |
| MinHook | v1.3.4（2025-03-28） | BSD-2-Clause（另含 HDE 反汇编器，同类条款） | 支持（x86/x64） | 可作 Detours 备选；二选一即可。[发布](https://github.com/TsudaKageyu/minhook/releases/tag/v1.3.4)、[许可证](https://github.com/TsudaKageyu/minhook/blob/v1.3.4/LICENSE.txt) |
| MCP C# SDK | v2.5.0（2026-12-18） | Apache-2.0，部分旧贡献仍为 MIT | 支持：.NET 9+ 的 Native AOT 含 win-x86 | stdio、Streamable HTTP 都支持；HTTP 服务端要用 `ModelContextProtocol.AspNetCore`。三个主包在 net10.0 / net11.0 下标了 `IsAotCompatible`（netstandard2.0 除外）；win-x86 AOT 发布未实测。[发布](https://github.com/modelcontextprotocol/csharp-sdk/releases/tag/v2.5.0)、[许可证](https://github.com/modelcontextprotocol/csharp-sdk/blob/v2.5.0/LICENSE)、[传输](https://github.com/modelcontextprotocol/csharp-sdk/blob/v2.5.0/docs/concepts/transports/transports.md)、[AOT 平台](https://learn.microsoft.com/dotnet/core/deploying/native-aot/) |
| QIQI.EProjectFile | 1.9.4（2024-08） | Unlicense（公有领域） | 支持（netstandard2.0 托管库） | README 自述“实验性”，可能丢数据；Native AOT 兼容性未查证。[仓库](https://github.com/OpenEpl/EProjectFile)、[NuGet](https://www.nuget.org/packages/QIQI.EProjectFile/1.9.4) |

## CivetWeb

`ELinker.fne` 实际用到的开源组件只有 CivetWeb 和 nlohmann/json。

正则搜索用 Windows 自带的 ICU（`icu.dll`，较早的系统用 `icuin.dll`），用到时才从系统目录加载，不随插件分发。

选型时排除的：cpp-httplib（README 写明不支持 32 位平台，没有做过 32 位的安全检查，监听默认允许共用端口）、Mongoose（GPL）、libmicrohttpd（LGPL）。

固定在提交而不是发布版：最新发布版 v1.16（2023-04）有已公开的漏洞，修复只在主分支上。主分支最新的 `588860e3` 有语法错误，编译不过，所以用它的前一个提交。

已公开的漏洞（2026-12-22 查 [NVD](https://nvd.nist.gov/vuln/search/results?query=civetweb) 和 [OpenCVE](https://app.opencve.io/cve/?product=civetweb&vendor=civetweb_project)，只列 2025 年以后的）：

| 编号 | 问题 | 为什么不受影响 |
| --- | --- | --- |
| CVE-2025-55763 | 地址解析堆溢出 | 已修复：`76e222bc`、`d5321963` 包含在 `3309a6ca` 里 |
| CVE-2025-9648 | `mg_handle_form_request` 死循环 | 已修复：`782e1890` 同样包含；我们也没有调用它 |
| CVE-2026-5789 | Windows 服务安装路径没有加引号 | 只影响独立程序（`src/main.c`），我们没有这个文件 |
| CVE-2026-29035 | WebSocket 解压越界写 | 要定义 `USE_WEBSOCKET`、`USE_ZLIB` 才会编译，我们都没有 |
| CVE-2026-124040 | HTTP/2 释放后使用 | 要定义 `USE_HTTP2`，我们没有，也没有 `http2.inl` |
| CVE-2026-135690 | HTTP/2 头解压越界读 | 同上 |

NVD 里另有几条提到 CivetWeb 的是 Pi-hole 自己的问题，与我们无关。升级版本或增加编译选项时要重新核对这张表。

补丁 `third_party\civetweb\elinker.patch`：修两个问题：停止服务时，已接受但还没处理的连接会被丢掉，套接字既不关闭也不断开（上游没有修复）；读超时偶尔会多等一整个超时。另有一处减小体积：定义 `ELINKER_CALLBACK_ONLY` 时，请求交给我们的回调后就返回，认证、文件服务、SSI、跳转、自定义错误页和访问日志的代码不链接进来。升级版本时要重新打这个补丁，`tests\core_test.cpp` 和 `tests\http_test.cpp` 里有对应的测试。回调必须处理所有请求（返回非 0），否则这个请求得不到回应。

编译选项见 `third_party\CMakeLists.txt`：关掉 TLS、CGI、文件服务和缓存头；把 `SOCKET_TIMEOUT_QUANTUM` 设成最大，否则它每 2 秒醒一次。

## e-packager（`open_external_code` 用，可选）

不随 `ELinker.fne` 分发，由 `scripts\install.ps1 -Packager <发布包 zip>` 解出 `e-packager.exe`，放到 `%LOCALAPPDATA%\ELinker\tools\`。发布包里没有许可证文件，两份许可证（`LICENSE`、`LICENSE.BlackMoonNG.txt`）放在 `third_party\e-packager\`，安装时一起复制过去。仓库里只有许可证，没有程序。

| 文件 | SHA-256 |
| --- | --- |
| `e-packager-v1.2.32-windows-win32.zip` | `6fcc12d4165065843a5f7f50c62051a952b52676db3d492f9732c612778cd1a8` |
| `e-packager.exe`（zip 内） | `7416fd0aee1c366f11b83b742ca3dac148da4b50c4e596ad6ec824779044e287` |

启动前核对 `e-packager.exe` 的 SHA-256（`src\external_code.h` 的 `kPackagerSha256` 和 `install.ps1` 各有一份，换版本时一起改）。

**更新检查。** 发布版每次启动都会去查新版本，没有选项能关。ELinker 把它放进 Job 对象，出站限到每秒 1 字节，看到结果行就结束进程。这样连接发不出数据，但仍可能有一次 `api.github.com` 的域名查询。

## 许可证依据与注意点

- Detours：`detours\LICENSE.md`：“MIT License … Copyright (c) Microsoft Corporation.”
- nlohmann/json：`nlohmann-json\LICENSE.MIT`。
- CivetWeb：`civetweb\LICENSE.md`。文件里还列了 Lua、SQLite、Duktape 等可选组件的许可证，我们没有编译那些部分。
- WebView2：`webview2\LICENSE.txt` 允许源码和二进制再分发，须保留版权声明，不得用微软名义背书；另有 `NOTICE.txt`。
- e-packager：`e-packager\LICENSE`（MIT）。发布包 zip 只有 exe 和 pdb，**没有许可证文件**，分发时要附上另存的 `LICENSE`。例外两处：
  - `src\compiler\blackmoon\` 来自 BlackMoonNG（MIT, JianHua Zhong），已另存 `e-packager\LICENSE.BlackMoonNG.txt`。
  - `elib\lib2.h` 是易语言 SDK 头文件的改版，仓库的 MIT 不能改变原版权方的授权范围。
- Preline：[v3.2.3 LICENSE](https://github.com/htmlstreamofficial/preline/blob/v3.2.3/LICENSE)，两份条款同时适用。
- 易语言 SDK（`<易语言安装目录>\sdk`）有明确但很窄的授权：
  - `sdk\cpp\docs.txt`：“版权均为大连大有吴涛易语言软件开发有限公司所有，仅授权给第三方用作开发易语言支持库或相关工具，禁止用于其他任何场合。”
  - `fnshare.*`、`untshare.*`、`delphi\e.pas` 文件头有同样意思的声明；`lib2.h`、`mtypes.h`、`krnllib.h`、`lang.h`、`PublicIDEFunctions.h` 文件头未见声明。
  - 结论：ELinker 开发支持库属授权用途；**公开再分发这些头文件未见明确授权**，它们不是开源软件。
  - IDE 根目录的 `LICENSE.txt` 是 Apache-2.0（Copyright 2019 weolar），不能当作 SDK 的授权。
- AutoLinker `elib\`：是上述 SDK 的改版（与 IDE 5.95 的版本差异较大）；`fnshare.h`、`untshare.h` 保留了限定用途声明。AutoLinker 根目录的 MIT 不覆盖这部分。AutoLinker 只作参考，不复制。

另存的许可证文件（校验时记录的相对路径）：

| 文件 | SHA-256 |
| --- | --- |
| `detours\LICENSE.md` | `b301808b732cfaa60df2b4b422d78cd97d2a15058b207e7e33f0535ba5170dd6` |
| `nlohmann-json\LICENSE.MIT` | `86b998c792894ccb911a1cb7994f7a9652894e7a094c0b5e45be2f553f45cf14` |
| `civetweb\LICENSE.md` | `bf567777c38932fe77d76ffe23529e2f415ae7a5cdf8ed6200a2a0236acc8440` |
| `webview2\LICENSE.txt` | `0af8f1b807512aae39c2ac1aa4d0cae65cabecb6fd554b8439a5162a0d6eca55` |
| `webview2\NOTICE.txt` | `106423785c5b7eba0a8e61d1837f2132e9c828e20ad530f565d981c1df60dd90` |
| `e-packager\LICENSE` | `5e3a256ebafbb7b17dc3b643a1251969144eac0b820966617c0b6c10423c5c3a` |
| `e-packager\LICENSE.BlackMoonNG.txt` | `b0dd4308f4620e2165723d5748cc6e726f35bf91cdc018165a1c4de0a67eeaf1` |

## 参考仓库自带副本是否改过（忽略换行和 BOM）

- `detours\`：与官方 main 的 `24357c6a`（2022-07）至 `f9204902`（2024-01）之间的 `src\` 相比，只有 `uimports.cpp` 一个空行位置不同，无实质改动。**它不等于 v4.0.1 标签**（虽然版本宏仍是 4.0.1）。官方 main 现为 `8ec4770`（2026-12-08），比参考副本新。自带副本没有 `Makefile` 和许可证文件。
- `thirdparty\json.hpp`：与官方 3.11.3 完全一致；e-packager 的 `thirdparty\json.hpp` 也一致。
- `thirdparty\WebView2.h` 及 x86/x64 `WebView2LoaderStatic.lib`：与 NuGet 1.0.3856.49 一致。

## 完整性核对

- json.hpp 与 [v3.11.3 发布说明](https://github.com/nlohmann/json/releases/tag/v3.11.3) 的 SHA-256 一致。
- e-packager 发布包与 GitHub 发布资产的 `digest` 一致；源码 zip 校验通过。
- WebView2 nupkg 的 SHA-512 与 NuGet 目录的 `packageHash` 一致。
- 两个 Detours 压缩包官方不提供哈希，只记录本地值。

## 编译环境要求（参考仓库的情况）

- VS 2026，工具集 v145；Windows SDK `10.0`（已装的最新版）；目标 Win32 / x86。
- C++20；主配置静态 MFC、多字节字符集，运行库 `/MT`。
- `static_lib_debug|Win32` 配置仍用 `v141_xp`，ELinker 不需要。
- 链接：`WebView2LoaderStatic.lib`，以及系统库 comctl32、advapi32、shell32、ole32、bcrypt、ws2_32、wininet（测试程序另用 winhttp）。
- 只有重新生成设置页时才需要 Node.js（`npm run build:ai-config-webview`）。
