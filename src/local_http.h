#pragma once

#include <string>
#include <string_view>

#include "function_ref.h"

// 向本机另一个易语言的端口发一个 HTTP 请求。
namespace local_http {

struct Reply {
    enum class Outcome {
        kReplied,  // 收到了完整的响应
        kNotSent,  // 连不上，或者没有发完，对方一定没有处理
        kLost,     // 发出去了，没收到完整的响应就断开了，对方可能处理过
        kGaveUp,   // 发出去了，keep_waiting 说不等了，对方可能处理过
    } outcome;
    int status = 0;
    std::string body;
};

// headers 每行以 \r\n 结尾，不用写 Host 和 Content-Length。
// keep_waiting 在等待期间最多隔 50 毫秒调用一次，返回 false 就立即放弃。
Reply Post(int port, std::string_view path, std::string_view headers, std::string_view body,
           FunctionRef<bool()> keep_waiting);

}  // namespace local_http
