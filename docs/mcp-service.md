# MCP 服务约定

MCP 服务内置于 `ELinker.fne` 中（每个 IDE 进程独立运行，无外部守护进程），通过 Streamable HTTP 对外提供 30 个工具：

```text
http://127.0.0.1:<端口>/mcp
```

## 连接、安全与线程模型

- **端口分配**：启动时从 `19300` 起独占监听，被占用则依次 `+1`（上限 `19319`）；启动后端口不变，IDE 关闭释放。因端口不与工程绑定，结果均带工程路径供 AI 核对。
- **本地隔离**：仅监听 `127.0.0.1`，校验 `Host`（仅允许 `127.0.0.1:<端口>` / `localhost:<端口>`），拒绝带 `Origin` 的请求（返回 403，无 CORS 头），请求体上限 16 MiB。设置页关闭连接开关时立即断开并停服。
- **协议范围**：遵循 MCP Streamable HTTP 规范，仅提供工具（Tools），不提供 Resources、Prompts 或服务端推送。初始化时的 `instructions` 与 [ai-instructions.md](ai-instructions.md) 保持一致（不超过 1500 字）。失败时在工具结果中标错并以中文给出原因与建议。
- **主线程派发**：IDE 访问全部派发至主线程，等待超时 5 秒即作废并返回“IDE 正在忙”；写入与编译执行前再次检查，若客户端已断开或排队超过 30 秒则作废。
- **短暂忙时自动等待**：用户按着鼠标点程序树、拖滚动条时，请求会从控件自己的消息循环进来，这时不能访问工程。ELinker 在工作线程里每隔 50 毫秒再试，一次请求总共最多等 2 秒，仍不行才返回“IDE 正在打开工程，或者正在执行别的操作”。没轮到执行的任务才会再试，所以写入不会做两次。开着对话框、菜单，正在移动窗口、预览、编译或编辑事务没结束时不这样等。客户端断开或服务停止时立即放弃。

## 通用读写规则

- **页面命名与文本格式**：按名称指定页面（如 `窗口程序集_启动窗口`；固定表为 `全局变量`、`数据类型`、`DLL命令`、`常量`）。文本统一 UTF-8、`\n` 换行，与 IDE 全选复制一致（屏蔽的“判断开始”写作 `.' 判断开始`）。
- **冲突检测与原子性**：每次写入读取内存中最新内容，只替换有变化的子程序，按作用域校验 SHA-256（`hash` 为整页、`item_hash` 为单子程序/声明块）；不匹配则拒绝并返回最新内容。工程只读、编译/调试中或存在模态框时直接拒写。
- **校验、撤销与备份**：写入后立即重读核对，异常则恢复原文并报告差异；操作支持 IDE 撤销并标记已修改，不自动保存工程。每次打开工程首次写入前自动备份至 `%LOCALAPPDATA%\ELinker\backup\`（保留最近 10 份）。工程有密码时，备份用同样的密码加密。
- **名称绑定与引用同步**：写入时按完全匹配立即绑定名称（已识别语句当场排版，结果中的 `hash`/`diff` 为排版后内容；未声明符号保留原文，待声明写入后重检）；遇同名项（跨程序集子程序、支持库/DLL/常量重名）在 `notes` 中列出消歧提示；已有调用因本次写入改为调用另一个同名子程序时，也在 `notes` 中指出。替换声明时同步更新引用，与本次写入同属一步撤销。
- **同名子程序与改名**：易语言编译时始终按名称查找子程序（先本程序集，类再查基类，最后取工程中最靠前的）。`rename_item`、`edit_code_item`、`edit_form` 改名后若有调用会改为调用另一个同名子程序，则拒绝且不改动工程，并指出是哪一处及处理办法；调用不受影响的正常改名。
- **分域操作**：常量走 `write_constants`，图片/声音走资源工具，窗口界面走窗口工具，均不走页文本写入工具。写入成功不代表语法正确，需调用 `compile` 校验。

## 信息查询

两项均无参数、只读；取不到的字段返回 `null`。

### `get_current_eide_info`

| 字段 | 类型 | 说明 |
| --- | --- | --- |
| `pid` / `port` | 整数 | IDE 进程号 / 当前服务端口 |
| `ide_path` / `ide_sha256` | 字符串 | IDE 主程序路径 / 小写 SHA-256 |
| `ide_supported` | 布尔 | 是否为已核对版本 |
| `plugin_version` | 字符串 | 插件版本 |
| `window_title` | 字符串 | IDE 主窗口标题原文 |
| `project_path` | 字符串或 null | 当前工程路径；未打开或未保存时为 `null` |

### `get_current_page_info`

| 字段 | 类型 | 说明 |
| --- | --- | --- |
| `project_path` | 字符串或 null | 当前工程路径 |
| `open` | 布尔 | 是否有已打开页面（`false` 时其余字段为 `null`） |
| `type` | 字符串或 null | `code`、`data_type`、`global_var`、`dll`、`form`、`constant`、`picture`、`sound`、`unknown` |
| `title` | 字符串或 null | 页面窗口标题原文 |
| `caret_row` / `caret_col` | 整数或 null | IDE 报告的光标行列原值 |

## 代码读写、改名与页面管理

| 工具 | 参数 | 说明 |
| --- | --- | --- |
| `list_pages` | 可选 `filter`（名称通配符） | 返回工程路径及各页名称、类型、`rows`（编辑器参考行数，非 `read_page` 精确行数） |
| `search_code` | `patterns`（1～16 项），可选 `page`、`case_insensitive`（默认 false）、`regex`（默认 false，按行匹配支持中文且限时）、`context`（0～5）、`offset`、`limit`（默认 100） | 返回命中页、行号、所在子程序、内容、总数及下一页 `offset`。长文本常量的正文也查：结果带 `constant` 和 `long_text`（首个命中行的 `line`、`text`，超过 200 字只给命中处附近；`matched_lines`），`line` 仍是常量页行号，一个常量只算一个结果；`context` 只取常量页的行。全文用 `read_constants` 的 `filter` 加 `full`，修改用 `write_constants` |
| `read_page` | `page`，可选 `start_line`、`line_count`（默认 1000） | 返回文本、起始行、总行数与 `hash` |
| `read_code_item` | `items`（1～20 组 `page`、`name`，可选 `occurrence`） | 批量读取子程序/声明：`text`、`lines`、`page_start_line`、`item_hash`；单项缺失不影响其余项。不读“常量”“图片”“声音”表：该项返回 `error`，提示改用 `read_constants` 或 `list_resources`（`edit_code_item` 对这几页同样拒绝） |
| `edit_code_item` | `page`、`name`、`item_hash`，`text` 或 `lines`（多组 `start`、`end`、`text`）二选一；可选 `occurrence`、`dry_run` | 按子程序或行号修改（行号从 1 起，`end = start - 1` 为插入，`text` 为空为删除，多组不可重叠）。保留未改空行；声明名变更时自动触发改名并返回 `renamed` |
| `rename_item` | `page`、`name`、`new_name`，可选 `member`（参数/局部变量/类型成员/DLL 参数）、`item_hash`、`dry_run` | 全工程联动改名（一步撤销，无法完整更新时整体不改）；返回 `pages`、`total`、`mentions`（文本/注释同名行）、`unclear`、`notes`；给常量改名不用给 `item_hash`。不返回 `snapshot_id`：改名同时改多页，只恢复一页会让引用断掉，要退回就再改名改回去，或在 IDE 里撤销，不要用更早的快照恢复单页 |
| `edit_page` | `page`、`edits`（多组 `old_text`、`new_text`，可选 `replace_all`），可选 `dry_run` | 查找替换（非 `replace_all` 时 `old_text` 须唯一，任一不满足则全不执行）；不触发改名 |
| `write_page` | `page`、`base_hash`、`text`，可选 `dry_run` | 整页替换（仅大范围重写使用），须校验 `base_hash`；不触发改名 |
| `restore_page` | `page`、`base_hash`，可选 `snapshot_id` | 恢复到 ELinker 写入前快照（默认最近一次） |
| `add_page` | `type`（`assembly`、`class`）、`name`，可选 `text` | 新建普通程序集或类，返回名称与 `hash` |
| `delete_page` | `page`、`base_hash` | 删除普通程序集或类（拒绝窗口程序集与固定表）；标注 `destructiveHint` |

写入的几条约定（`edit_page`、`write_page`、`edit_code_item`）：

- 这次改动的行里，文本字面量和注释以外的全角空格在写入前换成半角（`dry_run` 同样处理）：行首的按流程结构缩进，行尾的去掉，注释前留两个，其他留一个。声明行的备注和引号不配对的行不动。
- 写完和原来一样时，`changed` 为 false，没有 `snapshot_id`，也不留撤销步骤。
- 开头的 `.' ` 只能屏蔽流程语句；普通语句写成 `' 语句`。

## 常量与资源

| 工具 | 参数 | 说明 |
| --- | --- | --- |
| `read_constants` | 可选 `filter`、`full`（默认 false） | 返回常量名、类型（数值/文本/长文本/逻辑/日期/空/`invalid`）、值、公开、备注、`item_hash`；超 100 字文本默认截断，`length` 是全文字数（换行算 1 个）；常量页里的 `<文本长度: N>` 是 GBK 字节数（汉字 2，换行 2）；`item_hash` 只用于 `write_constants` |
| `write_constants` | `items`：`name`、`value`、`type`，可选 `new_name`、`public`、`comment`、`item_hash`、`delete` | 新增、修改、删除常量（含长文本）；改删已有项须带 `item_hash`，有一项对不上时整批都不改，多于一项时错误里会说明 |
| `list_resources` | 可选 `type`（`picture`、`sound`） | 列出资源名、大小、按文件头识别的真实格式（认不出时是 `unknown`）、公开、备注、`item_hash`（由名称、公开状态、备注和内容一起算出，不是文件的 SHA-256，只用于 `add_resource`、`delete_resource`） |
| `add_resource` | `type`、`name`、`file_path`，可选 `comment`、`public`、`item_hash` | 原样写入任意文件并逐字节核对；覆盖同名须带 `item_hash` |
| `export_resource` | `type`、`name`、`file_path` | 原样导出至文件（不覆盖已有文件） |
| `delete_resource` | `type`、`name`、`item_hash` | 删除指定资源；标注 `destructiveHint` |

## 模块与命令查询

| 工具 | 参数 | 说明 |
| --- | --- | --- |
| `list_modules` | 无 | 列出已导入易模块（名称、路径、文件是否存在）及工程引用支持库（文件名、名称、是否已加载） |
| `add_module` | `file_path` | 导入易模块并返回模块名 |
| `remove_module` | `file_path` 或 `name` | 移除易模块并返回代码中仍在引用它的位置；标注 `destructiveHint` |
| `check_support_library` | `name` | 检查支持库是否已安装、已勾选、可用（不修改全局勾选，未勾选时返回手动步骤） |
| `search_commands` | `query`，可选 `library`（支持库名、`模块` 或模块名）、`limit`（默认 20，上限 100） | 查询支持库命令/方法/类型/常量及易模块公开子程序/类方法/数据类型/DLL 命令/常量/全局变量（≤2 条时给完整说明） |

## 窗口界面

| 工具 | 参数 | 说明 |
| --- | --- | --- |
| `read_form` | `form`，可选 `components`、`depth`、`detail`（`outline`/`normal`/`full`）、`offset`、`limit`（默认 200） | 无需打开设计器；返回 `text`、`form_hash`、`total`（组件个数，不含窗口和菜单）、`detail`，可选 `assembly`、`next_offset` |
| `edit_form` | `form`、`form_hash`、`edits`，可选 `dry_run` | 顺序执行多项编辑（全成功或全不改，一步撤销）；返回新 `form_hash`、`changed` 及相关变动字段 |
| `add_form` | `name`，可选 `like`（复制已有窗口界面，不含代码）、`text` | 新建窗口，返回窗口名、`form_hash`、`assembly` 与未能照搬的 `skipped` |
| `delete_form` | `form`、`form_hash` | 删除窗口并保留其窗口程序集（转为普通程序集）；标注 `destructiveHint` |

### 窗口文本格式

每行一个组件：`类型 名称 左边,顶边,宽度,高度 属性=值 … 事件:已绑定事件`。两空格缩进表示层级，顺序即叠放次序；选择夹子项写在 `[子夹 N "标题"]` 下（从 1 起），菜单写在 `菜单` 下。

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

- **值写法**：文本加双引号（支持 `\"`、`\\`、`\r`、`\n`、`\t`），逻辑 `真`/`假`（JSON 支持 `true`/`false`），颜色 `#RRGGBB`，字体 `"宋体, 9, 粗体"`，列表 `["甲", "乙"]`。
- **详细级别**：`outline`（类型/名称/位置/标题/事件）、`normal`（仅非默认属性）、`full`（全属性与可绑定事件；菜单只给没有下级、不是分隔条的列出，不指名时只列一次）；默认策略为指定 `components` 时 `full`、组件 > 120 时 `outline`、其余 `normal`。
- **特殊标记**：与固定属性同名的库属性记为 `可视@0`；系统鼠标指针用数字编号（`0` 默认）；二进制/超长值记为 `（N字节）` / `（太长，共N字节）`（不可写回）；分页截断标记 `（续）` / `（含 N 个子组件）` 不可传入 `add_form`。

### `edit_form` 的 `edits` 操作

| `op` | 字段与说明 |
| --- | --- |
| `set` | `component`、`properties`，可选 `rect`；或 `copy_from` + `copy` 从同类组件复制自定义属性（皮肤等）；图片属性传文件完整路径 |
| `add` | `type`（传 `like` 可省）、`rect`，可选 `name`、`parent`、`tab`、`properties`、`like` |
| `delete` | `component`（连带删除子组件，保留事件子程序并列于 `kept_subs`） |
| `move` | `component`，加 `parent`（空串表窗口）、`tab`、`above`、`to_top`、`to_bottom` 至少一项 |
| `rename` | `component`、`new_name`（同步更新代码引用与事件子程序） |
| `bind` | `component`、`event`（生成参数正确的空事件子程序） |
| `unbind` | `component`、`event`，可选 `new_name`（给新名则改名保留，否则仅删空子程序） |
| `menu` | `text`（完整菜单文本，改名项附 `原名=旧名称`；空串移除菜单） |

`form_hash` 不匹配时仅当目标组件确有变更才拒绝并返回最新 `form_hash`；`changed` 超过 40 项时仅返回前 40 项并附 `changed_total`。

## 编译

| 工具 | 参数 | 说明 |
| --- | --- | --- |
| `compile` | `output_path`，可选 `target`（`auto`/`win_exe`/`win_console_exe`/`win_dll`/`ecom`，默认 `auto`）、`static`（EXE/DLL 默认 true） | 只编译不运行；自动处理弹窗；返回成功状态、产物大小、IDE 原文输出与带上下文行的 `diagnostics`（每条带 `severity`：`error` 或 `warning`，错误在前；警告没有位置、不影响 `ok`，最多 50 条，总数在 `warning_count`） |

- **`compile` 规则**：仅当产物确为本次新生成才算成功（失败不破坏旧文件）；未调用子程序同样检查；指定 `target` 不改动工程设置、修改标志或撤销栈。易模块默认 `ecom`（需程序名称，不可静态编译，可指定 `win_console_exe` 试编译）；无 `_启动子程序` 的窗口工程仅限 `win_exe`；`win_dll` 至少需一个公开子程序。

## 工程导出

| 工具 | 参数 | 说明 |
| --- | --- | --- |
| `export_project` | `folder_path` | 把打开的工程（含未保存的修改）导出成文本文件夹；只导出，不能还原成 `.e`，不改工程、不切换页面 |

- **内容**：`代码\` 每个程序集、类一个 `.txt`（同 `read_page`）；`窗口\` 每个窗口一个 `.txt`（同 `read_form` 读全部、`detail=normal`）；根目录 `全局变量.txt`、`数据类型.txt`、`DLL命令.txt`、`常量.txt`（长文本给全文，值的每一行前加 `|`）、`引用.txt`（支持库和模块路径）；`图片\`、`声音\` 按识别出的格式原样写出（认不出的用 `.bin`），备注和公开状态在各自的 `清单.txt`；`模块\` 每个模块一个 `.txt`，是它公开内容的声明。没有内容的项不生成文件。文本为不带 BOM 的 UTF-8，换行为 `\n`。
- **文件名**：Windows 不允许的字符换成 `_`，保留名、末尾的点和空格、超长、不分大小写的重名都会处理，改过的名称在清单 `.elinker-export.json` 里记有原名。
- **路径限制**：`folder_path` 最多 247 字（`\\?\` 开头的长路径写法除外），任何一级末尾不能是空格或点。里面的文件按长路径写入，不受 260 字限制；但最长的相对路径约 130 字，`folder_path` 超过约 130 字时，个别很长名字的文件可能有别的程序打不开。
- **再次导出**：内容没变的文件不重写；工程里已经没有的、清单里列出的旧文件删掉。只动清单里的文件。以下情况拒绝且什么都不写：文件夹非空又没有清单；清单属于另一个工程（按工程路径判断，没保存过的工程只认同一次打开）；清单里有越界路径或链接；要写的位置已有清单以外的文件。
- **失败**：某页、某个模块或资源读不出来时其余照常导出，返回 `failed` 列出，并保留该目录里上次导出的旧文件。被杀毒软件拦下的文件（例如资源里放的 exe）同样列入 `failed`。没写出来的图片、声音在 `清单.txt` 里注明“状态: 没有写出”。切换或关闭工程、停止服务、IDE 一直忙时中止。中止或写文件出错时说明写到了哪里，下次导出到同一文件夹可以接着做。
- **取舍**：文本先全部读完再写；图片和声音可达 128 MB，IDE 是 32 位进程，因此逐个读、逐个写，导出期间改过的资源以写到它时的内容为准。
- **返回**：`folder`、各类文件个数 `files`、`total_bytes`、`added`/`updated`/`removed`/`unchanged`、`failed`、`elapsed_ms`。
- **隐私**：有密码的工程导出后是明文；长文本常量可能含账号密钥；`引用.txt` 有本机路径。公开前要检查。

## 明确不做

不内置镜像同步（直接读写内存）、实例切换（多开独立端口）、命令执行/联网搜索/技能管理（由外部 AI 工具自身提供）以及黑月编译（按需再议）。不解包未打开的工程：需要参考时另开一个 IDE 打开它，各连各的端口。
