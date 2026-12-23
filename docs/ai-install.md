# AI 自动安装指引

本文档供 Claude Code、Codex 等 AI 助手阅读，用于帮用户完成 ELinker 安装与 MCP 接入。

## 前提与约束

- 环境要求：Windows 7 SP1+、易语言 5.95（实测 Windows 10；Windows 7 尚未实测；`e.exe` SHA-256 以 `368cbbd3` 开头）。
- Windows 7 / 8 / 8.1 需先安装微软更新 KB2999226（通用 C 运行库），`install.ps1` 会检查，缺少时停止并说明；这些系统不要带 `-Packager`。
- **禁止强行结束用户的 `e.exe` 进程**（可能丢失未保存工程）；若检测到易语言正在运行，必须先请用户手动保存并关闭。
- 脚本会自动备份原注册表与已有 `ELinker.fne` 至 `%LOCALAPPDATA%\ELinker\install-backup\`，禁止手动修改注册表替代脚本。

## 执行步骤

### 1. 确认仓库与易语言目录

- 若本地尚未克隆本仓库，先克隆：`git clone https://github.com/sxhoio/ELinker.git`（或从 Releases 下载发布包与脚本）。
- 检测易语言安装目录（读取注册表 `HKCU:\Software\FlySky\E\Install` 的 `Path`，若以 `\lib` 结尾则取其上级目录）：

```powershell
$p = (Get-ItemProperty 'HKCU:\Software\FlySky\E\Install' -ErrorAction SilentlyContinue).Path
if ($p) { if ($p -match '[\\/]lib[\\/]?$') { Split-Path ($p.TrimEnd('\','/')) -Parent } else { $p } }
```

- 确认该目录下存在 `e.exe` 和 `lib`；若检测不到或用户有多份易语言，先向用户确认目标目录（记为 `<IdeDir>`）。

### 2. 获取 `ELinker.fne`

按以下优先级准备插件文件（记为 `<FnePath>`）：
1. 若用户已提供 `ELinker.fne`，直接使用其路径。
2. 从 [Releases](https://github.com/sxhoio/ELinker/releases) 下载最新 `ELinker.fne`。
3. 若暂无发布包，在仓库根目录从源码构建（需 Visual Studio 2022 / 2026 与 CMake 3.25+）：

```powershell
.\scripts\build.ps1 -Config Release -NoTest -SdkDir "<IdeDir>\sdk\cpp\elib"
```

编译产物位于 `build\release\ELinker.fne`。

### 3. 检查并执行安装

- 检查是否存在运行中的易语言：

```powershell
Get-Process e -ErrorAction SilentlyContinue | Select-Object Id, Path
```

- 若有输出，提示用户保存工程并关闭**全部**易语言实例，等用户确认后再继续。
- 在仓库根目录执行安装脚本（建议先加 `-DryRun` 确认无误后正式执行）：

```powershell
powershell -ExecutionPolicy Bypass -File scripts\install.ps1 -IdeDir "<IdeDir>" -File "<FnePath>"
```

- **升级**：1.5.2 起用户可以在易语言左侧“ELinker”页签的“关于”里直接更新，重启易语言生效；旧版本或更新失败时，下载新的 `ELinker.fne` 后执行上面同一条命令。
- **可选（查看外部 `.e`/`.ec`）**：如用户需要 `open_external_code`，请用户手动下载 [e-packager v1.2.32-pre.1](https://github.com/sxhoio/e-packager/releases/tag/v1.2.32-pre.1) 的 `e-packager-v1.2.32-pre.1-windows-win32.zip`，在上面命令后追加 `-Packager "<zip路径>"`。

### 4. 配置 MCP 客户端

默认地址为 `http://127.0.0.1:19300/mcp`（多开易语言时依次 `+1`）：

- **Claude Code**：
  ```powershell
  claude mcp add --transport http elinker http://127.0.0.1:19300/mcp
  ```
- **Codex**：
  ```powershell
  codex mcp add elinker --url http://127.0.0.1:19300/mcp
  ```
- **其他支持 Streamable HTTP 的客户端**：按当前客户端的配置方式添加名称 `elinker`、URL `http://127.0.0.1:19300/mcp`。

### 5. 验证安装

1. 请用户启动易语言 5.95，确认左侧出现“ELinker”页签且“状态”显示运行中与监听端口（如端口非 `19300`，同步更新 MCP URL）。
2. 若当前会话已加载 `elinker` MCP，调用 `get_current_eide_info` 确认返回正常；否则提示用户重启/重载 AI 工具会话后验证。
