#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "ide/project.h"

// 常量、图片和声音的读写接口用到的类型，函数在 Workspace 里。除路径外，文本都是 UTF-8。
namespace records {

enum class Type {
    kNumber,    // 双精度小数，例如“3.14”
    kText,      // 一行文本
    kLongText,  // 长文本常量，可以有换行
    kLogic,     // “真”或“假”
    kDate,      // 例如“[2026年1月2日3时4分5秒]”
    kEmpty,     // 没有填值
    kInvalid,   // 用户填的内容 IDE 不认识，value 是原样的内容。只会读到，不能写入
};

struct Constant {
    std::string name;
    Type type;
    std::string value;                // 文本不带引号，以 \n 换行
    std::optional<int> full_length;   // 有值表示 value 只是开头的 100 个字，全文有这么多个字
    bool is_public;
    std::string comment;
    std::string hash;                 // 整个常量的 SHA-256，修改和删除时要带上
};

// 新增、修改或删除一个常量。没有指定的部分，修改时保持不变，新增时为空。
struct ConstantEdit {
    std::string name;                 // 现在的名称。没有这个常量，而且 hash 为空时，就是新增
    std::optional<Type> type;         // 修改时不指定就沿用原来的类型
    std::optional<std::string> value;
    std::optional<std::string> new_name;
    std::optional<bool> is_public;
    std::optional<std::string> comment;
    std::string hash;                 // 修改和删除已有的常量时必须有
    bool remove = false;
};
struct ConstantsWritten {
    struct Item {
        std::string name;             // 改名以后的名称
        std::optional<Type> type;     // 删除时为空。带换行的文本会存成长文本
        std::string hash;             // 删除时为空
        bool added;
    };
    std::vector<Item> items;          // 和参数一一对应
    std::string backup;               // 这次写入前新做的工程备份的路径，没有新做时为空
};

// 图片和声音。里面可以放任意文件，IDE 原样保存，不检查也不转换。
struct Resource {
    project::PageType type;           // kPicture 或 kSound
    std::string name;
    std::uint32_t size;
    std::string format;               // 按文件头识别，例如“png”；图片组是“image_list”，它只能列出和导出；认不出时是“unknown”
    bool is_public;
    std::string comment;
    std::string hash;                 // 连同名称、备注和内容的 SHA-256，替换和删除时要带上
};
struct ResourceFile {
    project::PageType type;
    std::string name;
    std::filesystem::path file;
    std::optional<std::string> comment;  // 替换时不指定就保持不变
    std::optional<bool> is_public;
    std::string hash;                    // 替换已有的资源时必须有
};
struct ResourceWritten {
    Resource resource;
    bool replaced;
    std::string backup;
};

}  // namespace records
