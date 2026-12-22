#pragma once

#include <string_view>

namespace compile {

// 静态编译成功后，IDE 会执行 tools\link.ini 里用户设的“链接后动作”（post_link_actionX）。
// ini 是这个文件的内容。返回其中有没有动作会直接启动编译出的程序；我们只编译不运行，有就不能静态编译。
bool StartsTarget(std::string_view ini);

}  // namespace compile
