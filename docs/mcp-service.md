# MCP 服务约定

MCP 服务直接运行在 `ELinker.fne` 里，每个 IDE 进程一个，没有别的程序。AI 工具用 Streamable HTTP 连接：

```text
http://127.0.0.1:<端口>/mcp
```

## 端口

- 默认端口 **19300**。
- 每次启动时从 19300 开始尝试监听，被占用就 +1，直到成功，最多试到 19319。都不可用时不启动服务，在设置页说明原因。
- 以“能否独占监听”为准，不要先检查再监听，避免两个 IDE 同时启动时抢到同一个端口。
- 启动后端口不变。IDE 关闭就释放，下一个启动的 IDE 可以使用。
- 端口取决于启动顺序，不和工程绑定。因此每个工具的结果都要带上工程信息，让 AI 能发现自己连错了 IDE。

## 安全

- 只监听 `127.0.0.1`。
- 校验 `Host`，只接受 `127.0.0.1:<端口>` 和 `localhost:<端口>`。
- 带 `Origin` 的请求一律拒绝（403），不返回任何跨域头。
- 请求体上限 16 MiB。
- 用户在设置页关闭“允许 AI 工具连接”后，立即断开连接并停止监听。重新打开时优先用原来的端口，被占用再按上面的规则找。

## 协议

- 按 MCP 官方规范实现 Streamable HTTP，只做工具功能，不做资源、提示词和服务端推送。
- 工具执行失败时，在工具结果里标记错误，并用中文说明原因和下一步该怎么办。

## 访问 IDE

凡是要访问 IDE 的工作都派到主线程，最多等 5 秒，超时返回“IDE 正在忙”。超时的请求必须作废，不能之后又执行。

## 工具

以下两个工具不带参数，标注为只读；其余工具见后面的“读写和编译工具”。取不到的字段填 `null`，不猜。

### `get_current_eide_info`

| 字段 | 类型 | 含义 |
| --- | --- | --- |
| `pid` | 整数 | IDE 进程号 |
| `port` | 整数 | 当前服务端口 |
| `ide_path` | 字符串 | IDE 主程序完整路径 |
| `ide_sha256` | 字符串 | 主程序文件的 SHA-256，小写 |
| `ide_supported` | 布尔 | 是不是我们核对过的版本 |
| `plugin_version` | 字符串 | 插件版本 |
| `window_title` | 字符串 | IDE 主窗口标题原文 |
| `project_path` | 字符串或 null | 当前工程的完整路径；没有工程、未保存过或无法确定时为 null |

### `get_current_page_info`

| 字段 | 类型 | 含义 |
| --- | --- | --- |
| `project_path` | 字符串或 null | 同上 |
| `open` | 布尔 | 有没有打开的页面；为 false 时下面的字段都是 null |
| `type` | 字符串或 null | `code`、`data_type`、`global_var`、`dll`、`form`、`constant`、`picture`、`sound`、`unknown` |
| `title` | 字符串或 null | 页面窗口标题原文 |
| `caret_row`、`caret_col` | 整数或 null | IDE 报告的光标行列，原值 |

## 读写和编译工具

底层由 `src/ide/`（读写、备份）和 `src/compile/`（编译）提供，工具层在 `src/*_tool.cpp` 和 `src/code_tools.cpp`。

通用规则：

- 页面用名称指定，例如 `窗口程序集_启动窗口`。固定表的名称是 `全局变量`、`数据类型`、`DLL命令`、`常量`。
- 文本一律 UTF-8、`\n` 换行，内容和在 IDE 里全选复制得到的一致；只有屏蔽的“判断开始”写成“.' 判断开始”（IDE 自己显示成“.判断开始断”）。
- **每次修改都先读一遍内存中最新的内容，在最新内容上改，只替换有变化的子程序。** 读取、核对和写入之间不能被用户的修改插进来。
- 冲突按改动范围判断：改一个子程序，只核对这个子程序有没有变；同一页别处被用户改过，不算冲突，也不能丢掉用户的改动。
- `hash` 是整页文本的 SHA-256，`item_hash` 是一个子程序或声明块的 SHA-256。对不上就拒绝，不做任何改动，并返回当前最新的内容，让 AI 不用再读一次。
- 写入后立即重读并比较。结果和预期不一致时恢复原文，并返回错误和差异位置。
- 写入要能在 IDE 里撤销，并让 IDE 知道工程已修改。不自动保存工程，由用户决定。
- 每次打开工程后的第一次写入之前，先把内存中的工程备份到 `%LOCALAPPDATA%\ELinker\backup\`，只保留最近 10 份。
- 工程只读、正在编译或调试、有模态框打开时，写入和编译返回错误，不排队等待。
- 常量用 `write_constants` 改，图片和声音用 `add_resource`、`delete_resource`，不走页文本的写入工具。
- 省往返、省 token：能一次做完的不分几次；同一段代码在结果里只出现一次；不返回用不上的字段。
- 写入成功只表示内容已经写进去，不表示语法正确：IDE 写入时不检查语句，要到编译或用户的光标离开那一行时才检查。工具说明里要写明，让 AI 先用 `search_commands` 查对命令，改完用 `compile` 找错。
- MCP 初始化时的 `instructions` 放一段简短的易语言写法要点和推荐的工具用法，不超过 1500 字。

功能范围参照 AutoLinker 的 MCP 接口。它要先生成工程镜像再读写，我们直接读写 IDE 内存，所以同类工具可以合并。工具说明用自己的话写。

### 第一批（初版）

| 工具 | 参数 | 结果 | 对应 AutoLinker |
| --- | --- | --- | --- |
| `list_pages` | 可选 `filter`（名称通配符） | 工程路径；每页的名称、类型、`rows`（IDE 编辑器里的行数，只用来比较大小；和 `read_page` 的行数不同，因为表头、空行、流程结束语句在两边算法不一样。取准确行数要生成全文，大工程超过 20 毫秒） | `list_files` |
| `search_code` | `patterns`（1～16 个文本），可选 `page`（名称通配符）、`case_insensitive`（默认 false）、`context`（前后行数，默认 0，最多 5）、`offset`、`limit`（默认 100） | 命中的页面、行号、所在子程序、内容；总数；下一页的 `offset` | `search_code` |
| `read_page` | `page`，可选 `start_line`、`line_count`（默认 1000） | 文本、起始行、总行数、`hash` | `read_file`、`read_files`、`read_real_file` |
| `read_code_item` | `items`（1～20 组 `page`、`name`，可选 `occurrence`） | `items`：每一项的 `page`、`name`、完整代码 `text`、行数 `lines`、整页里的首行号 `page_start_line`、`item_hash`。一次可以读多个函数；某一项找不到时只标明这一项，其他照常返回 | `read_code_item` |
| `edit_code_item` | `page`、`name`、`item_hash`，以及 `text`（整个替换）或 `lines`（若干组 `start`、`end`、`text`）二选一；可选 `occurrence`、`dry_run` | 按函数或按行修改。行号从子程序第一行数起为 1，和 `read_code_item` 返回的一致；`end` 比 `start` 小 1 表示插入，`text` 为空表示删除。多组行号都以修改前为准，不能重叠。返回新 `item_hash` 和改动的行 | 无 |
| `edit_page` | `page`、`edits`（若干组 `old_text`、`new_text`，可选 `replace_all`），可选 `dry_run` | 按内容查找替换，不需要 `hash`：在最新内容里 `old_text` 必须恰好出现一次，任何一组不符合就全部不执行。`dry_run` 只返回差异，不写入 | `edit_file`、`multi_edit_file`、`diff_file` |
| `write_page` | `page`、`base_hash`、`text`，可选 `dry_run` | 整页替换。会覆盖整页，所以必须核对整页的 `hash`。只在大范围重写时用，平时用上面两个 | `write_file`、`diff_file` |
| `restore_page` | `page`、`base_hash`，可选 `snapshot_id` | 恢复到 ELinker 某次写入之前的内容，默认最近一次 | `restore_file_snapshot` |
| `compile` | `output_path`，可选 `target`（`auto`、`win_exe`、`win_console_exe`、`win_dll`、`ecom`，默认 `auto`）、`static`（EXE 和 DLL 默认 true，易模块不适用） | 见下 | `compile_with_output_path` |

`compile` 的结果：是否成功、输出文件大小、IDE 输出的原文，以及 `diagnostics`（消息、页面、行号、出错行前后各两行）。行号必须和 `read_page` 的行一致，不能确定时填 `null`。没有被调用的子程序也会参与编译检查。`ecom` 暂不支持。只有输出文件确实是这次新生成的，才算成功；失败时旧文件不受影响。编译期间的保存框和提示框自动处理，内容放进结果。只编译，不运行。

### 第一批之后（1.1 版）

`read_code_item` 从 1.1 版起用 `items` 一次读多项。AI 用法说明（`docs/ai-instructions.md`）放在 MCP 初始化的 `instructions` 里，两处内容一致。新增的工具：

| 工具 | 参数 | 结果 |
| --- | --- | --- |
| `search_commands` | `query`，可选 `library`、`limit`（默认 20，最多 100） | 当前工程能用的支持库命令、对象方法、数据类型、常量，以及模块的公开子程序：名称、所属库、参数名和类型、哪些可省略、返回类型、说明。结果不超过两条时给完整说明。让 AI 不用猜命令名和参数 |
| `add_page` | `type`（`assembly`、`class`）、`name`，可选 `text` | 新页面的名称和 `hash` |
| `delete_page` | `page`、`base_hash` | 是否已删除。只允许普通程序集和类；窗口程序集和固定表拒绝。标注 `destructiveHint` |
| `read_constants` | 可选 `filter`（名称通配符）、`full`（默认 false） | 每个常量的名称、类型（数值、文本、长文本、逻辑、日期、空；IDE 不认识的内容为 `invalid`）、值、是否公开、备注、`item_hash`。超过 100 字的文本默认只给长度和开头 100 字，`full` 时给全文 |
| `write_constants` | `items`：`name`、`value`、`type`，可选 `new_name`、`public`、`comment`、`item_hash`、`delete` | 新增、修改、删除常量，含长文本常量。改和删已有的必须带 `item_hash` |
| `list_resources` | 可选 `type`（`picture`、`sound`） | 名称、大小、按文件头识别的真实格式、是否公开、备注、`item_hash`。图片和声音里可以放任意文件 |
| `add_resource` | `type`、`name`、`file_path`，可选 `comment`、`public`、`item_hash` | 加入任意文件，不做格式转换；同名已存在时必须带 `item_hash` 才替换。写入后逐字节核对 |
| `export_resource` | `type`、`name`、`file_path` | 原样导出成文件，不覆盖已有文件 |
| `delete_resource` | `type`、`name`、`item_hash` | 是否已删除。标注 `destructiveHint` |

### 第二批

- 模块：`list_imported_modules`、`add_module_to_project`、`remove_module_from_project`
- 支持库：`add_support_library_to_project`
- 查看其他 `.e`、`.ec` 文件的代码，只读，用 e-packager 解包

### 第三批

- 窗口界面的读取和修改（对应 `write_window`）

### 不做

| AutoLinker 的工具 | 原因 |
| --- | --- |
| `refresh_workspace_mirror` | 直接读 IDE 内存，没有镜像 |
| `list_instances`、`select_instance` | 每个 IDE 一个端口 |
| `exec_command`、`write_stdin`、`update_plan`、`read_skill_resource` | AI 工具自己就有 |
| `search_web_tavily`、`fetch_url`、`extract_web_document` | AI 工具自己就有，ELinker 不联网 |
| `refresh_dependency_catalog`、`search_available_modules`、`search_available_support_libraries` | AI 工具可以直接找文件，需要时再加 |
| 黑月编译 | 需要时再加 |
