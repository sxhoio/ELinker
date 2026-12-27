#pragma once

#include <optional>
#include <string>
#include <vector>

#include "compile/compile.h"

// 编译在 IDE 主线程上的那一半：触发编译，期间接管输出和提示框，结束后把 IDE 恢复原样。
// 都只能在主线程调用。
namespace compile {

// 工程自身的类型。没有工程、正在调试、工程只读等不能编译的情况都抛 Error。
Target ProjectTarget();

struct IdeOutcome {
    std::string output;              // IDE 输出的原文，GBK
    std::vector<Prompt> prompts;     // text 是 GBK
    bool uncertain = false;          // 出现过拿不准的提示框，结果不能当作成功
    std::string crash;               // IDE 内部出错的说明，UTF-8；没有出错时为空
    std::optional<Host::Line> jump;  // IDE 报错时跳到的位置
};

// 编译成 target，写到 path（系统代码页编码，文件不能已经存在）。
// IDE 不支持这样编译时抛 Error；编译失败不抛，看 output。
IdeOutcome CompileInIde(const std::string& path, Target target, bool static_link, const Host& host);

// 编译当前工程并调试运行，程序一启动就返回，有没有启动看 debug_run::GetState。现在不能启动时抛 Error 或 project::Error。
IdeOutcome RunInIde(const Host& host);

}  // namespace compile
