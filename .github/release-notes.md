## 1.8.1

- 兼容 `InlineAssembler.fne`（内联汇编支持库）等会挂钩内部入口的插件：允许“屏蔽语句”与“检查语句文字”入口存在插件挂钩，读写与编译不再因此停用，同时保持写后复核与回滚兜底。
- 同步修复编译前入口校验对“检查语句文字”6 字节指令边界的判断，兼容对被截断指令填充 `NOP` / `INT 3` 的挂钩方式。
- 从 1.5 升级请先看 [1.6.0 的说明](https://github.com/sxhoio/ELinker/releases/tag/v1.6.0)（端口有变化）。

**安装**：1.5.2 起在“关于”页点“更新”，重启易语言生效；第一次安装请下载 `ELinker.fne`，按 [README](https://github.com/sxhoio/ELinker#快速安装) 操作。以前版本的改动见 [发布页](https://github.com/sxhoio/ELinker/releases)。
