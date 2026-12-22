#include "compile/prompts.h"

#include "text.h"

namespace compile {
namespace {

// 链接器没有输出时，IDE 每隔 13 秒问一次要不要终止。链接大工程本来就慢，所以先等，总共超过这么久才放弃。
constexpr ULONGLONG kLinkLimit = 10 * 60 * 1000;

bool Contains(std::string_view text, std::wstring_view part) {
    return text.find(ToGbk(part)) != std::string_view::npos;
}

}  // namespace

Answer Decide(std::string_view text, UINT type, ULONGLONG elapsed_ms) {
    constexpr Answer kYes{IDYES, "是", true};
    constexpr Answer kNo{IDNO, "否", true};
    // tools\link.dll：链接器，或者用户在 link.ini 里设的链接后动作，长时间没有响应。
    if (Contains(text, L"长时间无响应")) {
        return elapsed_ms < kLinkLimit ? kNo : kYes;
    }
    // tools\link.dll：链接错误超过 30 条，问要不要中止。继续也不会成功。
    if (Contains(text, L"是否中止链接")) {
        return kYes;
    }
    // 易模块编译成功后，问要不要复制到系统模块目录。那会改动用户的易语言目录。
    if (Contains(text, L"复制进系统模块库目录")) {
        return kNo;
    }
    // 引用的易模块文件变了，问要不要更新工程里的引用信息。那会改动工程；答“否”时 IDE 不编译。
    if (Contains(text, L"需要更新其引用信息")) {
        return kNo;
    }
    switch (type & MB_TYPEMASK) {
        case MB_OK:
            return {IDOK, "确定", true};  // 只是告知，没有选择
        case MB_YESNO:
        case MB_YESNOCANCEL:
            return {IDNO, "否", false};
        case MB_ABORTRETRYIGNORE:
            return {IDABORT, "中止", false};
        default:
            return {IDCANCEL, "取消", false};
    }
}

}  // namespace compile
