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

凡是要访问 IDE 的工作都派到主线程，最多等 5 秒，超时返回“IDE 正在忙”。超时的请求必须作废，不能之后又执行。写入和编译动手前再确认一次：客户端已经断开，或从收到请求起超过 30 秒，就作废。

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
- 窗口界面用 `read_form`、`edit_form`、`add_form`、`delete_form`（见“1.3 版”），同样不走页文本的写入工具。
- 省往返、省 token：能一次做完的不分几次；同一段代码在结果里只出现一次；不返回用不上的字段。
- 写入成功只表示内容已经写进去，不表示语法正确：IDE 写入时不检查语句，要到编译或用户的光标离开那一行时才检查。工具说明里要写明，让 AI 先用 `search_commands` 查对命令，改完用 `compile` 找错。
- MCP 初始化时的 `instructions` 放一段简短的易语言写法要点和推荐的工具用法，不超过 1500 字。

功能范围参照 AutoLinker 的 MCP 接口。它要先生成工程镜像再读写，我们直接读写 IDE 内存，所以同类工具可以合并。工具说明用自己的话写。

### 第一批（初版）

| 工具 | 参数 | 结果 | 对应 AutoLinker |
| --- | --- | --- | --- |
| `list_pages` | 可选 `filter`（名称通配符） | 工程路径；每页的名称、类型、`rows`（IDE 编辑器里的行数，只用来比较大小；和 `read_page` 的行数不同，因为表头、空行、流程结束语句在两边算法不一样。取准确行数要生成全文，大工程超过 20 毫秒） | `list_files` |
| `search_code` | `patterns`（1～16 个文本），可选 `page`（名称通配符）、`case_insensitive`（默认 false）、`regex`（默认 false，按行匹配正则）、`context`（前后行数，默认 0，最多 5）、`offset`、`limit`（默认 100） | 命中的页面、行号、所在子程序、内容；总数；下一页的 `offset` | `search_code` |
| `read_page` | `page`，可选 `start_line`、`line_count`（默认 1000） | 文本、起始行、总行数、`hash` | `read_file`、`read_files`、`read_real_file` |
| `read_code_item` | `items`（1～20 组 `page`、`name`，可选 `occurrence`） | `items`：每一项的 `page`、`name`、完整代码 `text`、行数 `lines`、整页里的首行号 `page_start_line`、`item_hash`。一次可以读多个函数；某一项找不到时只标明这一项，其他照常返回 | `read_code_item` |
| `edit_code_item` | `page`、`name`、`item_hash`，以及 `text`（整个替换）或 `lines`（若干组 `start`、`end`、`text`）二选一；可选 `occurrence`、`dry_run` | 按函数或按行修改。行号从子程序第一行数起为 1，和 `read_code_item` 返回的一致；`end` 比 `start` 小 1 表示插入，`text` 为空表示删除。多组行号都以修改前为准，不能重叠。返回新 `item_hash` 和改动的行 | 无 |
| `edit_page` | `page`、`edits`（若干组 `old_text`、`new_text`，可选 `replace_all`），可选 `dry_run` | 按内容查找替换，不需要 `hash`：在最新内容里 `old_text` 必须恰好出现一次，任何一组不符合就全部不执行。`dry_run` 只返回差异，不写入 | `edit_file`、`multi_edit_file`、`diff_file` |
| `write_page` | `page`、`base_hash`、`text`，可选 `dry_run` | 整页替换。会覆盖整页，所以必须核对整页的 `hash`。只在大范围重写时用，平时用上面两个 | `write_file`、`diff_file` |
| `restore_page` | `page`、`base_hash`，可选 `snapshot_id` | 恢复到 ELinker 某次写入之前的内容，默认最近一次 | `restore_file_snapshot` |
| `compile` | `output_path`，可选 `target`（`auto`、`win_exe`、`win_console_exe`、`win_dll`、`ecom`，默认 `auto`）、`static`（EXE 和 DLL 默认 true，易模块不适用） | 见下 | `compile_with_output_path` |

`compile` 的结果：是否成功、输出文件大小、IDE 输出的原文，以及 `diagnostics`（消息、页面、行号、出错行前后各两行）。行号必须和 `read_page` 的行一致，不能确定时填 `null`。没有被调用的子程序也会参与编译检查。`target` 的实际规则见下面“1.4 版”。只有输出文件确实是这次新生成的，才算成功；失败时旧文件不受影响。编译期间的保存框和提示框自动处理，内容放进结果。只编译，不运行。

### 第一批之后（1.1 版）

`read_code_item` 从 1.1 版起用 `items` 一次读多项。AI 用法说明（`docs/ai-instructions.md`）放在 MCP 初始化的 `instructions` 里，两处内容一致。新增的工具：

| 工具 | 参数 | 结果 |
| --- | --- | --- |
| `search_commands` | `query`，可选 `library`、`limit`（默认 20，最多 100） | 当前工程能用的支持库命令、对象方法、数据类型、常量，以及模块的公开子程序、类方法、数据类型、DLL 命令、常量、全局变量：名称、所属库（来自模块的写成“模块 模块名”）、参数名和类型、哪些可省略、返回类型、说明。`library` 除了支持库，还可以写“模块”（只查模块）或某个模块名。结果不超过两条时给完整说明。让 AI 不用猜命令名和参数 |
| `add_page` | `type`（`assembly`、`class`）、`name`，可选 `text` | 新页面的名称和 `hash` |
| `delete_page` | `page`、`base_hash` | 是否已删除。只允许普通程序集和类；窗口程序集和固定表拒绝。标注 `destructiveHint` |
| `read_constants` | 可选 `filter`（名称通配符）、`full`（默认 false） | 每个常量的名称、类型（数值、文本、长文本、逻辑、日期、空；IDE 不认识的内容为 `invalid`）、值、是否公开、备注、`item_hash`。超过 100 字的文本默认只给长度和开头 100 字，`full` 时给全文 |
| `write_constants` | `items`：`name`、`value`、`type`，可选 `new_name`、`public`、`comment`、`item_hash`、`delete` | 新增、修改、删除常量，含长文本常量。改和删已有的必须带 `item_hash` |
| `list_resources` | 可选 `type`（`picture`、`sound`） | 名称、大小、按文件头识别的真实格式、是否公开、备注、`item_hash`。图片和声音里可以放任意文件 |
| `add_resource` | `type`、`name`、`file_path`，可选 `comment`、`public`、`item_hash` | 加入任意文件，不做格式转换；同名已存在时必须带 `item_hash` 才替换。写入后逐字节核对 |
| `export_resource` | `type`、`name`、`file_path` | 原样导出成文件，不覆盖已有文件 |
| `delete_resource` | `type`、`name`、`item_hash` | 是否已删除。标注 `destructiveHint` |

### 1.2 版

**改名自动更新引用。** 和在 IDE 里手动改名一样，所有用到的地方一起变，编译能直接通过。

- `edit_code_item` 改的内容里声明的名称变了，就当作改名处理，引用自动更新，结果里多一个 `renamed`，不用另外调用工具。`edit_page`、`write_page` 不当作改名。
- 只改名用 `rename_item`。覆盖子程序、类方法、参数、局部变量、程序集变量、全局变量、数据类型及成员、DLL 命令及参数、程序集和类的名称、常量。
- 还没编译过的语句里只有文字没有引用，也要一起改；只改真正指向它的名称，不改文本、注释里的同名文字和别处的同名局部变量。
- 整个改名是一步撤销。做不到全部更新时整体不改，并说明原因。

**保留空行。** 改函数时，没有要求改的空行一行都不能少。

**数据类型成员的“传址”** 能写入。

新增的工具：

| 工具 | 参数 | 结果 |
| --- | --- | --- |
| `rename_item` | `page`、`name`、`new_name`，可选 `member`（参数、局部变量、数据类型的成员、DLL 命令的参数）、`item_hash`、`dry_run` | 改名，所有用到的地方一起变。改了哪些页、各几处（`pages`、`total`）；`mentions` 是文本和注释里还有旧名称的行；`unclear` 是本来就有错、看不出指向谁的语句；`notes` 是带来的影响，例如事件不再触发 |
| `list_modules` | 无 | 已导入的易模块：名称、路径、文件是否存在；工程引用的支持库：文件名、名称、是否已加载 |
| `add_module` | `file_path` | 导入后的名称；已导入或文件无效时说明 |
| `remove_module` | `file_path` 或 `name` | 是否已移除；代码里还在用它的地方 |
| `check_support_library` | `name` | 这个支持库是否已安装、已勾选、可用。勾选是用户的全局设置，工具不改；没勾选时返回手动勾选的步骤，由 AI 转告用户 |

### 1.3 版：窗口界面

新增的工具：

| 工具 | 参数 | 结果 |
| --- | --- | --- |
| `read_form` | `form`，可选 `components`（只看这几个组件、菜单或窗口自己）、`depth`、`detail`（`outline`、`normal`、`full`）、`offset`、`limit`（默认 200） | `text`、`form_hash`、`total`、`detail`，有窗口程序集时带 `assembly`，没列完时带 `next_offset`。不用打开设计器 |
| `edit_form` | `form`、`form_hash`、`edits`（见下），可选 `dry_run` | 新的 `form_hash`、`changed`（改过和新增的组件的现在内容），以及用得上的 `removed`、`new_subs`、`kept_subs`、`renamed`、`notes`、`backup` |
| `add_form` | `name`，可选 `like`（照着已有窗口复制界面，不复制代码）、`text`（下面的格式） | 窗口名、`form_hash`、`assembly`；`text` 里有照搬不了的内容时列在 `skipped` |
| `delete_form` | `form`、`form_hash` | 和在 IDE 里删除一样，窗口程序集保留下来，变成普通程序集。标注 `destructiveHint` |

**`text` 的格式。** 每个组件一行：`类型 名称 左边,顶边,宽度,高度 属性=值 … 事件:已绑定的事件`。缩进两格表示层级，选择夹的子组件写在 `[子夹 N "标题"]` 下面（从 1 数起）。窗口菜单写在 `菜单` 下面，一项一行，缩进表示下一级。

```text
窗口 启动窗口 50,50,725,467 标题="示例" 事件:创建完毕
  菜单
    文件菜单 "文件(&F)"
      退出菜单 "退出" 快捷键=Ctrl+Q 事件:被选择
  分组框 分组框1 16,216,112,88
    按钮 按钮2 16,24,80,48 标题="确定" 事件:被单击
  选择夹 选择夹1 296,200,232,80 子夹管理=["夹1", "夹2"]
    [子夹 1 "夹1"]
      标签 标签3 16,32,48,24 标题="说明"
  按钮 按钮1 208,88,72,40 标题="退出" 禁止=真
```

- 先后就是叠放次序，写在后面的盖住前面的。读、新建都一样，所以读出来的文本能照原样建出来。
- 值的写法就是修改时的写法：文本加引号（`\"`、`\\`、`\r`、`\n`、`\t` 转义），逻辑 `真`、`假`（JSON 里也可以用 `true`、`false`），颜色 `#RRGGBB`，字体 `"宋体, 9, 粗体"`，列表 `["甲", "乙"]`。
- `normal` 只写和默认值不同的属性；支持库自己格式的数据不写。`outline` 只有类型、名称、位置、标题和事件。`full` 写全部属性，并在下一行列出能绑定的事件：每种组件只列一次，后面的写 `可绑定: 同按钮1`；参数也只写一次。
- 默认：指名了 `components` 时为 `full`；组件超过 120 个时为 `outline`；否则 `normal`。
- 和固定属性重名的支持库属性写成 `可视@0`。
- `鼠标指针` 写系统指针的编号，`0` 是默认；放了光标文件的写成 `（N字节）`。
- 图片等二进制内容写成 `（N字节）`；太长的值写成 `（太长，共N字节）`。这两种都不能写回。
- 分批或限层时，为看清层级带上的上级标 `（续）`，没展开的子组件标 `（含 N 个子组件）`；这样的文本不能交给 `add_form`。
- 组件超过 40 个时，`changed` 只给前 40 个，另给 `changed_total`。写入成功后万一读不出新内容，改给 `changed_names`，不报失败。`dry_run` 只给 `changed_names`。

**`edits`。** 按顺序执行，后面的可以用前面刚新增、刚改名的组件；全部成功或全部不改，是一步撤销。名称写窗口名表示窗口自己。写法不对时指出是第几个操作、哪个字段、应该怎么写。

| `op` | 字段 |
| --- | --- |
| `set` | `component`、`properties`（只写要改的），可选 `rect`；`copy_from` 加 `copy` 从同类组件复制指定的属性 |
| `add` | `type`（`like` 给了可以不写）、`rect`，可选 `name`、`parent`、`tab`、`properties`、`like` |
| `delete` | `component`。子组件一起删；事件子程序保留，列在 `kept_subs` |
| `move` | `component`，加 `parent`（空文本是窗口）、`tab`、`above`、`to_top`、`to_bottom` 中的至少一个。改坐标用 `set` |
| `rename` | `component`、`new_name`。代码里的引用和事件子程序一起改 |
| `bind` | `component`、`event`。新建参数正确的空子程序，再用 `edit_code_item` 填内容 |
| `unbind` | `component`、`event`，可选 `new_name`。给了就把子程序改名；不给只删空的子程序 |
| `menu` | `text`，整个菜单（和读出来的菜单部分同样的写法，改菜单名加 `原名=旧名称`）。空文本表示去掉菜单 |

- `form_hash` 对不上时，只有要改的组件真的变了才拒绝；拒绝时返回最新的 `form_hash`。
- 图片属性给文件的完整路径。第三方组件的自定义数据（皮肤等）不能直接写，用 `copy_from` 从同类组件复制；有些选择夹的子夹不能改。
- 要求和代码一样：写后核对、失败恢复、能撤销、标记已修改、不丢没保存的内容；不自动保存工程。

### 1.4 版

补齐和 AutoLinker 对外工具的差距，同时做稳、做快、做小。体积上限仍是 1 MB。

新增的工具：

| 工具 | 参数 | 结果 |
| --- | --- | --- |
| `open_external_code` | `file_path` | 把别的 `.e`、`.ec` 解包成文本。`output_dir`、代码文件清单（`files`，文件多时为 `folders` 和 `largest_files`）、`file_count`、`assemblies`、`subs`、`dependencies`、`missing`（没导出或没解开的内容）、`kind`、`source`、`cached`、`next`（怎样看） |

**查看别的工程和模块的代码：`open_external_code`**

- 参数 `file_path`：`.e` 或 `.ec` 的完整路径。只读，不影响当前工程，不要求已打开工程。
- 用 e-packager（固定 v1.2.32）解包到 `%LOCALAPPDATA%\ELinker\external\`。AI 工具用自己的读文件能力去看，ELinker 不另做读取工具。只保留最近 5 份；源文件没变时直接用上次的结果。
- e-packager 是可选文件，放在 `%LOCALAPPDATA%\ELinker\tools\`，由安装脚本放入，启动前核对 SHA-256。没装时返回安装办法。ELinker 不联网下载。
- 不弹出任何窗口或声音，不残留进程，一次只解一个，最多 60 秒，停止服务时立即中止，不占用 IDE 主线程。有密码的文件返回明确的错误。

**编译易模块和指定类型：`compile` 的 `target`**

- 易模块工程：`auto` 和 `ecom` 编译出 `.ec`；要试运行，用 `win_console_exe` 编译出控制台程序。
- 其他工程：可以指定 `win_exe`、`win_console_exe`、`win_dll`，和工程自身类型不同也行。
- 没有 `_启动子程序` 的窗口工程只能编成 `win_exe`。
- `win_dll` 至少要有一个公开的子程序。
- `ecom` 只用于易模块工程，不能给 `static=true`，工程必须设置程序名称。
- 只影响这一次编译。工程设置、“已修改”状态、撤销记录都不变，编译失败、中途出错也一样。IDE 本身不允许的组合返回原因。

**查模块的完整接口：`search_commands`**

- 除了模块的公开子程序和类方法，还能查数据类型（含成员）、DLL 命令（含参数）、常量、全局变量。能确定来自哪个模块就写模块名。

**正则搜索：`search_code` 的 `regex`（默认 false）**

- 按行匹配，支持中文，可以和 `case_insensitive` 一起用。写法不对时说明错在哪。单次有时间上限，复杂的表达式不能拖住服务。

**窗口读取**：整窗读取变快，反复读取不再多占内存。

### 不做

| AutoLinker 的工具 | 原因 |
| --- | --- |
| `refresh_workspace_mirror` | 直接读 IDE 内存，没有镜像 |
| `list_instances`、`select_instance` | 每个 IDE 一个端口 |
| `exec_command`、`write_stdin`、`update_plan`、`read_skill_resource` | AI 工具自己就有 |
| `search_web_tavily`、`fetch_url`、`extract_web_document` | AI 工具自己就有，ELinker 不联网 |
| `refresh_dependency_catalog`、`search_available_modules`、`search_available_support_libraries` | AI 工具可以直接找文件，需要时再加 |
| 黑月编译 | 需要时再加 |
