#include "arguments.h"

#include <algorithm>

using nlohmann::json;

namespace {

bool HasType(const json& value, const std::string& type) {
    return type == "string"    ? value.is_string()
           : type == "integer" ? value.is_number_integer()
           : type == "boolean" ? value.is_boolean()
           : type == "array"   ? value.is_array()
                               : value.is_object();
}

const char* TypeName(const std::string& type) {
    return type == "string"    ? "字符串"
           : type == "integer" ? "整数"
           : type == "boolean" ? " true 或 false"
           : type == "array"   ? "数组"
                               : "对象";
}

std::string CheckObject(const json& schema, const json& object, const std::string& path);

// path 是参数的名称，例如 patterns[2]。
std::string CheckValue(const json& schema, const json& value, const std::string& path) {
    const std::string type = schema.at("type");
    if (!HasType(value, type)) {
        return "参数 " + path + " 必须是" + TypeName(type);
    }
    if (type == "object" && schema.contains("properties")) {
        return CheckObject(schema, value, path + ".");
    }
    if (const auto choices = schema.find("enum"); choices != schema.end() && std::ranges::find(*choices, value) == choices->end()) {
        std::string known;
        for (const json& choice : *choices) {
            known += (known.empty() ? "" : "、") + choice.get<std::string>();
        }
        return "参数 " + path + " 只能是：" + known;
    }
    if (type == "integer" && (value < schema.at("minimum") || value > schema.at("maximum"))) {
        return "参数 " + path + " 必须在 " + schema["minimum"].dump() + " 到 " + schema["maximum"].dump() + " 之间";
    }
    if (type == "array") {
        if (value.size() < schema.at("minItems") || value.size() > schema.at("maxItems")) {
            return "参数 " + path + " 必须有 " + schema["minItems"].dump() + " 到 " + schema["maxItems"].dump() + " 项";
        }
        for (std::size_t i = 0; i < value.size(); ++i) {
            if (std::string problem = CheckValue(schema.at("items"), value[i], path + "[" + std::to_string(i) + "]");
                !problem.empty()) {
                return problem;
            }
        }
    }
    return {};
}

std::string CheckObject(const json& schema, const json& object, const std::string& path) {
    const json& properties = schema.at("properties");
    for (const auto& [name, value] : object.items()) {
        const auto property = properties.find(name);
        if (property == properties.end()) {
            std::string known;
            for (const auto& [key, unused] : properties.items()) {
                known += (known.empty() ? "" : "、") + key;
            }
            return "没有参数 " + path + name + (known.empty() ? "，这个工具不带参数" : "，可用的有：" + known);
        }
        if (std::string problem = CheckValue(*property, value, path + name); !problem.empty()) {
            return problem;
        }
    }
    for (const std::string name : schema.value("required", json::array())) {
        if (!object.contains(name)) {
            return "缺少参数 " + path + name;
        }
    }
    return {};
}

}  // namespace

std::string CheckArguments(const json& schema, const json& arguments) {
    return CheckObject(schema, arguments, "");
}

nlohmann::json ParseJson(std::string_view text) {
    nlohmann::json result;
    nlohmann::detail::json_sax_dom_parser<nlohmann::json> builder(result, false);
    if (!nlohmann::json::sax_parse(text.begin(), text.end(), &builder)) {
        return nlohmann::json::value_t::discarded;
    }
    return result;
}

nlohmann::json JsonObject(std::initializer_list<std::pair<const char*, nlohmann::json>> members) {
    nlohmann::json object = nlohmann::json::object();
    for (const auto& [key, value] : members) {
        object.emplace(key, value);
    }
    return object;
}
