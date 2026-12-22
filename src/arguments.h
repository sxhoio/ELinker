#pragma once

#include <nlohmann/json.hpp>
#include <string>

// 按工具的 inputSchema 核对参数，返回第一处不符合的说明；都符合返回空。
// 只支持我们用到的关键字：type、enum、properties、required、items、minimum、maximum、minItems、maxItems。
// 没有写在 properties 里的参数一律不接受，避免 AI 写错参数名却以为生效了。
// 嵌套的对象同样检查；schema 里没给它写 properties 时放行，由工具自己核对。
std::string CheckArguments(const nlohmann::json& schema, const nlohmann::json& arguments);
