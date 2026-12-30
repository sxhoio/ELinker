# ELinker

易语言 5.95 / 5.93 的原生 IDE 插件（单文件 `ELinker.fne`），内置本地 MCP 服务，让 Claude Code、Codex 等 AI 工具直接读写、编辑窗口界面并编译当前工程，同时修复易语言启动、打开工程、关闭时拖卡整个系统的问题。

当前版本 1.8.0；重要工程请自行留好备份。

## 快速安装

环境要求：Windows 7 SP1+、易语言 5.95 或 5.93（实测 Windows 10；Windows 7 尚未实测）。5.93 原版只核对过内部入口，还没有在 IDE 里实测。装了“易语言增强补丁”的 5.95 也能用（v1.3 实测），以后的补丁版本不保证；不能用时“状态”页会写明原因。Windows 7 / 8 / 8.1 需先安装微软更新 KB2999226，且不支持正则搜索。

### 方式一：让 AI 帮你装

直接把下面这句话发给 Claude Code、Codex 等 AI 工具，AI 会按 [AI 安装指引](docs/ai-install.md) 自动完成检查、安装与 MCP 配置：

```text
请帮我安装 ELinker 并配置 MCP。仓库地址：https://github.com/sxhoio/ELinker，请先阅读其中的 docs/ai-install.md 再按步骤执行。
```

### 方式二：手动安装

1. **获取插件**：从 [Releases](https://github.com/sxhoio/ELinker/releases) 下载 `ELinker.fne`（暂无发布包时请按 [构建说明](docs/build.md) 编译）。
2. **安装到易语言**：保存工程并关闭易语言，在仓库根目录执行（替换为你的实际路径）：

```powershell
powershell -ExecutionPolicy Bypass -File scripts\install.ps1 -IdeDir "C:\易语言目录" -File "C:\下载目录\ELinker.fne"
```

   - 脚本会自动备份原配置，复制文件到 `lib` 并勾选启用；也可手动复制到 `lib` 后在“工具 → 支持库配置”勾选。
   - 升级：1.5.2 起在“ELinker”页签的“关于”里点“更新”即可，重启易语言生效；也可以执行同一条命令。卸载将 `-File "..."` 替换为 `-Uninstall`。
   - 装好后左侧多出“ELinker”页签，可在其中查看服务地址与开关连接。

3. **接入 AI 工具**（默认地址 `http://127.0.0.1:19300/mcp` 由所有打开的易语言共用，多开也只配这一个）：

```powershell
claude mcp add --transport http elinker http://127.0.0.1:19300/mcp   # Claude Code
codex mcp add elinker --url http://127.0.0.1:19300/mcp               # Codex
```

其他支持 Streamable HTTP 的客户端填写同一地址即可。开着多个易语言时，AI 用 `project` 参数指明要操作的工程；每个易语言另有自己的端口（`19301` 起，见设置页），只想让 AI 碰一个工程时就连它。升级、参考别的工程等见 [使用说明](docs/guide.md)。

## 技术细节

### 核心能力

共提供 32 个 MCP 工具，详细参数与格式见 [MCP 服务约定](docs/mcp-service.md)。

| 模块 | 能力 |
| --- | --- |
| 代码读取 | IDE 与当前页状态、页面列表、文本/正则搜索、按页或按子程序批量读取 |
| 代码写入与改名 | 按子程序/行号/查找替换/整页写入、写前快照恢复、立即绑定名称、全工程引用联动改名 |
| 窗口界面 | 缩进文本格式读取、批量属性/布局/菜单修改、增删窗口、事件绑定与组件改名联动 |
| 页面与资源 | 增删程序集与类、读写常量（含长文本）、导入/导出/删除图片与声音资源 |
| 模块与命令 | 查支持库与易模块命令、导入/移除易模块、检查支持库启用状态 |
| 编译 | 按指定目标编译并返回诊断行号（只编译不运行）；超过 20 秒先返回编号，AI 可以先做别的，回头取结果 |
| 保存 | 把工程保存到原来的文件，默认关闭，要在设置页勾选“允许 AI 保存工程”；保存前先备份旧文件 |
| 调试运行 | 启动、停止调试运行，读取 `输出调试文本` 的内容，默认关闭，要在设置页勾选“允许 AI 运行工程” |
| 导出 | 整个工程一次导出成文本文件夹，便于通读、用 Git 对比和备份（只导出，不能还原成 `.e`） |

### 架构与安全

- **单文件原生实现**：纯 Win32 C++（无独立后台进程、无 WebView2），所有 IDE 访问均派发至主线程并带超时保护。
- **可撤销与自动备份**：修改直接作用于当前工程，写后立即读回核对，异常自动回滚；支持 IDE 撤销且不自动保存（只有你允许后，AI 才能用 `save_project` 保存），每次打开工程首次写入前自动备份至 `%LOCALAPPDATA%\ELinker\backup\`。出严重错误时，可用同一文件夹里的恢复文件[找回没存盘的改动](docs/guide.md#找回没存盘的改动)（个别内容可能找不回）。
- **本地隔离**：仅监听 `127.0.0.1`，校验 `Host`，拒绝带 `Origin` 的跨站请求；不收集数据，日志仅留在本机。只有检查和下载更新时访问 GitHub（默认每天自动检查一次，请求里只有插件版本号），可在“关于”里关掉。

### 卡顿修复

易语言左侧“支持库”和“程序”树节点可达上万个，节点增删会逐条向后台监听程序发送通知并占用窗口全局锁，导致启动、加载工程或关闭 IDE 时拖卡整个系统。ELinker 屏蔽这两棵树的节点增删通知（安装即生效）；代价是读屏软件无法收到这两棵树的增删节点事件。

### 性能（耗时和内存为 1.4 版实测，插件体积为 1.8.0）

常驻 3 个线程，空闲 60 秒 CPU 占用为 0%。大工程查询耗时（中位数 / P95）：列出页面 `3.9 / 5.9 ms`，读最长页 `10.1 / 13.0 ms`，搜索 `46.8 / 59.7 ms`。

| 指标 | ELinker | AutoLinker 5.6.0 |
| --- | --- | --- |
| 插件体积（1.8.0） | 1.32 MB | 17.72 MB |
| 启动占用主线程（中位数，1.4） | 2.8 ms | 48.4 ms |
| 专用内存增量（1.4） | 0.1 MB | 2.2 MB |

> 注：两列出自不同轮次测试；AutoLinker 功能范围更广，上表仅用于说明 ELinker 的开销。更多实测数据见 [使用说明](docs/guide.md#实测耗时)。

### 已知限制

- 写入成功不代表语法正确，需调用 `compile` 验证。
- 扩展界面组件的皮肤、字体、图片仅支持从同类组件复制。
- 扩展界面选择夹不支持修改子夹或指定组件所属子夹。

完整限制清单见 [使用说明](docs/guide.md#已知限制)。

### 源码构建与文档

构建需要 Visual Studio 2022 / 2026、CMake 和易语言支持库 SDK，执行 `.\scripts\build.ps1 -Config Release` 即可。

- [AI 安装指引](docs/ai-install.md) — 给 AI 工具阅读的自动安装与接入步骤
- [使用说明](docs/guide.md) — 安装补充、编译规则、全部限制与耗时
- [MCP 服务约定](docs/mcp-service.md) — 端口、安全机制、32 个工具参数与窗口格式
- [构建说明](docs/build.md) — 编译环境、测试与体积控制
- [依赖与开源组件](docs/dependencies.md) — 第三方库版本、补丁与许可证

## 授权

ELinker 采用自定义[非商业许可协议](LICENSE)：允许非商业目的免费使用、修改和再分发（须保留版权声明、协议全文与第三方许可证）；未经书面许可不得用于任何商业用途。

内置第三方开源组件（均为 MIT）：[CivetWeb](https://github.com/civetweb/civetweb)、[nlohmann/json](https://github.com/nlohmann/json)、[Microsoft Detours](https://github.com/microsoft/Detours)。详情见 [依赖与开源组件](docs/dependencies.md)。

## 致谢

ELinker 受 [AutoLinker](https://github.com/aiqinxuancai/AutoLinker) 启发，感谢作者 [@aiqinxuancai](https://github.com/aiqinxuancai) 公开的逆向笔记、接口文档以及开源工具 [e-packager](https://github.com/aiqinxuancai/e-packager)。ELinker 代码独立编写，感谢作者分享宝贵经验。
