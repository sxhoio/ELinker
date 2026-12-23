#pragma once

#include <nlohmann/json.hpp>
#include <string>
#include <initializer_list>
#include <string_view>
#include <utility>

// 按工具的 inputSchema 核对参数，返回第一处不符合的说明；都符合返回空。
// 只支持我们用到的关键字：type、enum、properties、required、items、minimum、maximum、minItems、maxItems。
// 没有写在 properties 里的参数一律不接受，避免 AI 写错参数名却以为生效了。
// 嵌套的对象同样检查；schema 里没给它写 properties 时放行，由工具自己核对。
std::string CheckArguments(const nlohmann::json& schema, const nlohmann::json& arguments);

// 解析一段 JSON，不合法时返回 is_discarded() 的值。解析请一律用它：nlohmann::json::parse 会多链接一套带回调的解析器。
nlohmann::json ParseJson(std::string_view text);

// 拼结果用的 JSON 对象。和 nlohmann::json 的 {{键, 值}, ...} 写法得到的一样，但每一项少占几十字节代码。
nlohmann::json JsonObject(std::initializer_list<std::pair<const char*, nlohmann::json>> members);
