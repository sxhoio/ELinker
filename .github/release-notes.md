## 1.7.1

- 支持修改和新建类的基类：用 `add_page`、`edit_page`、`write_page` 或 `edit_code_item` 编辑 `.程序集` 行即可设置、更换或清空基类，支持继承当前工程里的类和已导入易模块里的公开类，并自动拦截循环继承。
- 支持通过 `.程序集` 行修改类的“公开”状态以及程序集、类的备注，与普通编辑一样支持一步撤销和重做。
- 从 1.5 升级请先看 [1.6.0 的说明](https://github.com/sxhoio/ELinker/releases/tag/v1.6.0)（端口有变化）。

**安装**：1.5.2 起在“关于”页点“更新”，重启易语言生效；第一次安装请下载 `ELinker.fne`，按 [README](https://github.com/sxhoio/ELinker#快速安装) 操作。以前版本的改动见 [发布页](https://github.com/sxhoio/ELinker/releases)。
