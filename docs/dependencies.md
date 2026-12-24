# 依赖与开源组件

本文档列出 ELinker 实际链接、调用及构建依赖的第三方组件、许可证路径与安全核对记录。

## 内置开源组件（随 `ELinker.fne` 链接）

| 组件 | 固定版本 / 提交 | 用途 | 许可证 | 仓库内路径 |
| --- | --- | --- | --- | --- |
| [CivetWeb](https://github.com/civetweb/civetweb) | `3309a6ca`（2026-04-19）+ 本地补丁 | 本机 HTTP 服务 | MIT | `third_party/civetweb/`（`LICENSE.md`） |
| [nlohmann/json](https://github.com/nlohmann/json) | `3.11.3` | JSON 序列化与解析 | MIT | `third_party/nlohmann/`（`LICENSE.MIT`） |
| [Microsoft Detours](https://github.com/microsoft/Detours) | `f9204902` | 编译期间临时拦截 IDE 函数 | MIT | `third_party/detours/`（`LICENSE.md`） |

> 注：CivetWeb 的 `LICENSE.md` 中附带 Lua、SQLite、Duktape 等可选模块说明，ELinker 均未编译。

## 系统组件与构建依赖

- **Windows 系统组件**：运行时使用系统自带 UCRT、Win32/Winsock/BCrypt 等组件；正则搜索按需从系统目录加载自带 ICU（`icu.dll` / `icuin.dll`），不随插件分发。Windows 10 之前的系统需安装 KB2999226 才有 UCRT；ICU 从 Windows 10 1703 起自带，缺少时仅正则搜索不可用。
- **易语言支持库 SDK（构建期）**：易语言自带 `sdk\cpp\elib` 头文件仅授权“开发易语言支持库或相关工具”，未明确允许公开再分发，因此不收入仓库，构建时从用户本机易语言安装目录读取（详见 [build.md](build.md)）。

## CivetWeb 补丁与漏洞核对

选用主分支 `3309a6ca` 而非 v1.16（后者存在已公开漏洞）。编译配置见 `third_party/CMakeLists.txt`（关闭 TLS、CGI、文件服务与缓存头，增大 `SOCKET_TIMEOUT_QUANTUM` 避免空闲轮询）。

**本地补丁（`third_party/civetweb/elinker.patch`）**
1. 修复停服时已 accept 但未处理连接泄漏套接字的问题；修复读超时偶发双倍等待的问题。
2. 新增 `ELINKER_CALLBACK_ONLY`：请求直接由回调处理，裁剪认证、静态文件、SSI、重定向与访问日志（省 ~19 KB）。
3. 监听线程先等待首字节再投递工作线程，避免空闲连接占满工作线程（最多挂起 32 条，满时关闭最早连接，超时关闭）。
4. 新增 `mg_elinker_share`：服务启动后再加入一个与其他进程共用的非阻塞监听套接字，用可以取消的 `AcceptEx` 接受连接（`accept` 在连接被别的进程抢走时会卡住），接到的套接字从创建起就不让子进程继承；可按回调先让出 20 毫秒，同时处理的连接有上限，不影响自己端口上的连接。监听线程里的期限用 `GetTickCount64` 计，不受用户改系统时间影响。
5. 工作线程空闲 5 秒后退出，只留 2 个。

升级 CivetWeb 时须重打补丁并重跑 `core_test` / `http_test`，同时重新核对下表（2026-12-22 查 NVD / OpenCVE，列 2025 年以来条目）：

| CVE | 问题 | 不受影响原因 |
| --- | --- | --- |
| CVE-2025-55763 | 地址解析堆溢出 | `3309a6ca` 已含修复（`76e222bc`、`d5321963`） |
| CVE-2025-9648 | `mg_handle_form_request` 死循环 | `3309a6ca` 已含修复（`782e1890`）且未调用 |
| CVE-2026-5789 | Windows 服务安装路径未加引号 | 仅影响独立程序 `src/main.c`（未引入） |
| CVE-2026-29035 | WebSocket 解压越界写 | 未启用 `USE_WEBSOCKET` / `USE_ZLIB` |
| CVE-2026-124040 / 135690 | HTTP/2 内存问题 | 未启用 `USE_HTTP2` 且无 `http2.inl` |
