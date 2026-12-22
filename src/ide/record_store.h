#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "ide/project.h"

// 直接读写工程里的常量、图片和声音。工具层用 Workspace::ReadConstants 等函数。
//
// 三种内容放在同一个集合里，每条记录有一个编号，代码按编号引用它们。所以修改和改名要保留编号，不能先删再加。
// 没有名称的常量行也是一条记录，这里原样返回，不会顺带改动它们。
namespace project {

struct RecordName {
    std::uint32_t id;
    PageType type;     // kConstant、kPicture 或 kSound
    std::string name;  // 没有名称的行为空
    bool hidden;       // 模块带来的，不显示在页里
};

// 全部三种记录的名称，按工程里的先后。
std::vector<RecordName> ListRecords();

struct Record {
    std::uint32_t id;
    std::string content;  // IDE 里的原始字节，格式见 record_format.h
};

// 全部常量，包括模块里隐藏的和没有名称的。
std::vector<Record> ReadConstants();
// 一条记录的内容。找不到时抛 kNotFound。
std::string ReadRecord(std::uint32_t id);

struct RecordChange {
    std::uint32_t id;      // 0 表示新增，加在最后
    std::string expected;  // 调用者以为的当前内容，对不上就都不改；新增时不用
    std::string content;   // 新的内容；空表示删除
};

// 只能在主线程调用。全部改动是一步撤销，提交后工程变为“已修改”。不打开页，不切换界面。
// 抛 kBusy、kNoProject、kReadOnly、kNotFound、kChanged、kUnsupported 时工程没有任何改动；
// 抛 kFailed 时说明里写了有没有恢复；抛 kDisabled 时可能没能恢复，要让用户检查。
void ChangeRecords(PageType type, const std::vector<RecordChange>& changes);

}  // namespace project
