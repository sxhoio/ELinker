// 页文本的纯文字处理。这里只有读出来的写法。
#include <windows.h>

#include "check.h"
#include "ide/code_text.h"
#include "text.h"

int main() {
    const TestData data;
    const auto show = [](const std::string& text) { return code_text::ShowMaskedSwitch(text); };
    CHECK(show(".判断开始断 (甲 ＝ 1)") == ".' 判断开始 (甲 ＝ 1)");
    // 缩进、行数和换行符不变；屏蔽开头后面的分支原样。
    CHECK(show(".子程序 甲\r\n\r\n    .判断开始断 (甲)\r\n        ' 乙\r\n    .判断 (丙)\r\n\r\n") ==
          ".子程序 甲\r\n\r\n    .' 判断开始 (甲)\r\n        ' 乙\r\n    .判断 (丙)\r\n\r\n");
    // 注释、文本常量和名称里的同样文字不动。
    for (const std::string& kept :
         {std::string("' .判断开始断 (甲)"), std::string("    甲 ＝ “.判断开始断 (乙)”"),
          std::string("调试输出 (甲)  ' .判断开始断 (乙)"), std::string(".判断开始断开 ()"), std::string(".判断开始 (甲)"),
          std::string(".' 判断开始 (甲)"), std::string()}) {
        CHECK(show(kept) == kept);
    }
    // IDE 里的原始字节是 GBK。
    CHECK(show(ToGbk(L"    .判断开始断 (甲)\r\n")) == ToGbk(L"    .' 判断开始 (甲)\r\n"));
    // 换过的写法和原来的算同一段代码，也能认出是屏蔽的语句。
    CHECK(code_text::SameCode(".判断开始断 (甲)", show(".判断开始断 (甲)")));
    CHECK(code_text::Unmask(show(".判断开始断 (甲)")) == ".判断开始 (甲)");
    return Failures();
}
