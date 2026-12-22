#pragma once

#include <stdexcept>

namespace compile {

// 编译不能进行或没有成功。内容是给调用者看的原因，UTF-8。
struct Error : std::runtime_error {
    using std::runtime_error::runtime_error;
};

}  // namespace compile
