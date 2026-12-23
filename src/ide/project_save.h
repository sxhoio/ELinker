#pragma once

#include <filesystem>
#include <string>

#include "ide/project.h"

// 把工程保存到它自己的文件，和用户按 Ctrl+S 走同一段代码。出错抛 Error，说明见 project.h。
namespace project {

struct SaveTarget {
    std::string path;  // GBK，一定不为空
    bool modified;     // 有没保存的修改
    bool protected_by_password;
    Identity identity;
};

// 现在能不能保存。没存过盘、不是普通源程序、正在调试、用户正在打字时抛 Error。只能在主线程调用。
SaveTarget CheckSavable();

struct SaveOutcome {
    bool saved;     // IDE 认为写成了，标记已经变成“未修改”
    bool warned;    // 写成了，但 IDE 有提醒：旧文件没能改名成 .bak
    bool modified;  // 保存前有没有没保存的修改
};

// 检查还是 target 那次打开的那个文件，再保存。不会弹出“另存为”和出错提示。只能在主线程调用。
// 没写成时原来的文件可能已经坏了或者没了，由调用者还原；IDE 里的修改都还在。
SaveOutcome Save(const SaveTarget& target);

// IDE 以为保存好了，其实文件不对：让它重新认为工程有修改，关闭时会提醒用户。只能在主线程调用。
void MarkModified();

// 以下可以在任意线程调用。
// 有密码的工程文件：内容已经加密。
bool IsEncryptedFile(const std::filesystem::path& path);
// 工程文件从头到尾是完整的。有密码时只能看出它是加密的。
bool IsWholeFile(const std::filesystem::path& path, bool protected_by_password);

}  // namespace project
