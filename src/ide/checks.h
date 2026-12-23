#pragma once

#include <string>
#include <string_view>

#include "hash.h"
#include "ide/gbk.h"
#include "ide/workspace.h"

// 写入接口共用的小工具：转成 GBK、检查名称、计算 SHA-256。不接触 IDE，可以在任意线程使用。
namespace checks {

// what 是出错时怎么称呼这段文本，例如“名称”。
inline std::string Gbk(std::string_view text, const std::string& what) {
    std::string bad;
    auto gbk = Utf8ToGbk(text, bad);
    if (!gbk) {
        throw Workspace::Problem(what + "里的“" + bad + "”不在 GBK 字符集里，易语言不能保存它");
    }
    return *std::move(gbk);
}

// 检查新名称是否合法，返回它的 GBK 形式。
inline std::string Name(const std::string& name) {
    std::string gbk = Gbk(name, "名称");
    bool ok = !gbk.empty() && gbk.size() <= 255 && !(gbk[0] >= '0' && gbk[0] <= '9');
    for (std::size_t i = 0; i < name.size() && ok; ++i) {
        const char c = name[i];
        ok = (c & 0x80) || c == '_' || (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
    }
    if (!ok) {
        throw Workspace::Problem("名称“" + name + "”不合法。要以汉字、字母或下划线开头，只能有汉字、字母、数字和下划线");
    }
    return gbk;
}

inline std::string Sha256(std::string_view data) {
    Sha256Hash hash;
    hash.Add(data);
    std::string hex = hash.Finish();
    if (hex.empty()) {
        throw Workspace::Problem("计算 SHA-256 失败");
    }
    return hex;
}

}  // namespace checks
