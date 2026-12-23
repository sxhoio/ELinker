# 依赖与开源组件

本文档列出 ELinker 实际链接、调用及构建依赖的第三方组件、许可证路径与安全核对记录。

## 内置开源组件（随 `ELinker.fne` 链接）

| 组件 | 固定版本 / 提交 | 用途 | 许可证 | 仓库内路径 |
| --- | --- | --- | --- | --- |
| [CivetWeb](https://github.com/civetweb/civetweb) | `3309a6ca`（2026-04-19）+ 本地补丁 | 本机 HTTP 服务 | MIT | `third_party/civetweb/`（`LICENSE.md`） |
| [nlohmann/json](https://github.com/nlohmann/json) | `3.11.3` | JSON 序列化与解析 | MIT | `third_party/nlohmann/`（`LICENSE.MIT`） |
| [Microsoft Detours](https://github.com/microsoft/Detours) | `f9204902` | 编译期间临时拦截 IDE 函数 | MIT | `third_party/detours/`（`LICENSE.md`） |

> 注：CivetWeb 的 `LICENSE.md` 中附带 Lua、SQLite、Duktape 等可选模块说明，ELinker 均未编译。

## 可选外部工具（不打包进插件）

| 组件 | 固定版本 | 用途 | 许可证 | 许可证文件 |
| --- | --- | --- | --- | --- |
| [e-packager](https://github.com/aiqinxuancai/e-packager) | `v1.2.32-pre.1` | `open_external_code` 解包外部 `.e`/`.ec` | MIT（含 BlackMoonNG MIT 例外） | `third_party/e-packager/LICENSE`、`LICENSE.BlackMoonNG.txt` |

- 原项目是 [aiqinxuancai/e-packager](https://github.com/aiqinxuancai/e-packager)，感谢作者。ELinker 使用 [sxhoio/e-packager](https://github.com/sxhoio/e-packager/releases/tag/v1.2.32-pre.1) 的构建：由 GitHub Actions 用原项目 `v1.2.32` 的同一份源码（提交 `0e79efda`，未修改）自动编译，因此文件哈希和原项目发布的包不同。
- 仓库仅保留许可证文件，不包含二进制。使用 `scripts\install.ps1 -Packager <zip>` 安装时会自动核对以下 SHA-256，并将程序与两份许可证复制至 `%LOCALAPPDATA%\ELinker\tools\`：
  - `e-packager-v1.2.32-pre.1-windows-win32.zip`：`a70bfaf9a1c97bcfd57a5f8159a1edb20cb40ffe931cae2e2f6178bdc8035992`
  - `e-packager.exe`：`921e713d2ab40be8652d449e8016194954b71e890c6133d66e461d60c681efde`
- 启动前由 `src/external_code.h`（`kPackagerSha256`）再次校验哈希。
- **网络限制**：版本号含 `pre` 的 e-packager 启动时不检查更新（正式版本号的会检查，且无关闭参数）；ELinker 仍将其放入 Job 对象限制出站速率为 1 B/s，并在读取结果后立即终止进程，作为第二道保险。

## 系统组件与构建依赖

- **Windows 系统组件**：运行时使用系统自带 UCRT、Win32/Winsock/BCrypt 等组件；正则搜索按需从系统目录加载自带 ICU（`icu.dll` / `icuin.dll`），不随插件分发。Windows 10 之前的系统需安装 KB2999226 才有 UCRT；ICU 从 Windows 10 1703 起自带，缺少时仅正则搜索不可用。
- **易语言支持库 SDK（构建期）**：易语言自带 `sdk\cpp\elib` 头文件仅授权“开发易语言支持库或相关工具”，未明确允许公开再分发，因此不收入仓库，构建时从用户本机易语言安装目录读取（详见 [build.md](build.md)）。

## CivetWeb 补丁与漏洞核对

选用主分支 `3309a6ca` 而非 v1.16（后者存在已公开漏洞）。编译配置见 `third_party/CMakeLists.txt`（关闭 TLS、CGI、文件服务与缓存头，增大 `SOCKET_TIMEOUT_QUANTUM` 避免空闲轮询）。

**本地补丁（`third_party/civetweb/elinker.patch`）**
1. 修复停服时已 accept 但未处理连接泄漏套接字的问题；修复读超时偶发双倍等待的问题。
2. 新增 `ELINKER_CALLBACK_ONLY`：请求直接由回调处理，裁剪认证、静态文件、SSI、重定向与访问日志（省 ~19 KB）。
3. 监听线程先等待首字节再投递工作线程，避免空闲连接占满工作线程（最多挂起 32 条，满时关闭最早连接，超时关闭）。

升级 CivetWeb 时须重打补丁并重跑 `core_test` / `http_test`，同时重新核对下表（2026-12-22 查 NVD / OpenCVE，列 2025 年以来条目）：

| CVE | 问题 | 不受影响原因 |
| --- | --- | --- |
| CVE-2025-55763 | 地址解析堆溢出 | `3309a6ca` 已含修复（`76e222bc`、`d5321963`） |
| CVE-2025-9648 | `mg_handle_form_request` 死循环 | `3309a6ca` 已含修复（`782e1890`）且未调用 |
| CVE-2026-5789 | Windows 服务安装路径未加引号 | 仅影响独立程序 `src/main.c`（未引入） |
| CVE-2026-29035 | WebSocket 解压越界写 | 未启用 `USE_WEBSOCKET` / `USE_ZLIB` |
| CVE-2026-124040 / 135690 | HTTP/2 内存问题 | 未启用 `USE_HTTP2` 且无 `http2.inl` |
