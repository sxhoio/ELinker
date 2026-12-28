#pragma once

#include <string>

#include "ide/project.h"

// 新建和删除程序集、类。不经过剪贴板，不打开新页，不切换界面。工具层用 Workspace::AddPage 和 DeletePage。
namespace project {

struct NewPage {
    std::string name;
    bool is_class = false;
    std::string base_class;    // 类可选基类名（GBK），空串表示默认基类
    bool is_public = false;    // 类是否公开
    std::string remark;        // 备注（GBK）
    std::string parse_source;  // 交给 IDE 解析的文本（首行不含基类），GBK，以 \r\n 分行
    std::string source;        // 期望得到的完整页文本，包括“.程序集”行，GBK，以 \r\n 分行
    int var_count = 0;         // source 里程序集变量和子程序的个数，用来核对解析结果
    int sub_count = 0;
};

struct AddResult {
    bool matched;      // false 表示 IDE 得到的内容和 source 不同，已经撤销，工程和原来一样
    PageId id;
    std::string text;  // IDE 实际得到的整页内容
};

// 都只能在主线程调用，整个操作是一步撤销，提交后工程变为“已修改”。
// 抛 kBusy、kNoProject、kReadOnly、kNotFound、kChanged、kUnsupported 时工程没有任何改动；
// 抛 kFailed 或 kDisabled 时可能没能恢复，要让用户检查。
AddResult AddPage(const NewPage& page);
// 只能删除普通程序集和类。expected 是调用者以为的当前内容。这一页如果开着，会先关掉。
void DeletePage(PageId id, const std::string& expected);

}  // namespace project
