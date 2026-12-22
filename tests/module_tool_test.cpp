// 模块工具里不需要 IDE 的部分：找引用、认模块文件。
#include <windows.h>

#include "check.h"
#include "module_tool.h"

namespace {

void TestUses() {
    const std::unordered_set<std::string> names = {"取网页", "网页类", "#版本号", "全局缓存"};
    const auto uses = FindSymbolUses(
        ".版本 2\n"
        ".程序集 程序集1, , , 取网页\n"
        ".子程序 _启动子程序, 整数型, , 网页类的备注\n"
        ".局部变量 对象, 网页类, , , 取网页\n"
        ".局部变量 文本, 文本型\n"
        "\n"
        "文本 ＝ 取网页 (“取网页”, #版本号)  ' 全局缓存\n"
        "' 取网页 ()\n"
        ".如果 (全局缓存＝“”)\n"
        "    对象.取网页 ()\n"
        "    取网页2 ()\n"
        ".如果结束\n"
        "返回 (取网页 () ＋ 取网页 ())\n",
        names);
    for (const SymbolUse& use : uses) {
        std::printf("%d %s %s\n", use.line, use.sub.c_str(), use.name.c_str());
    }
    CHECK(uses.size() == 5);
    CHECK(uses.size() == 5 && uses[0].line == 4 && uses[0].name == "网页类" && uses[0].sub == "_启动子程序");
    CHECK(uses.size() == 5 && uses[1].line == 7 && uses[1].name == "取网页");
    CHECK(uses.size() == 5 && uses[2].name == "#版本号");
    CHECK(uses.size() == 5 && uses[3].line == 9 && uses[3].name == "全局缓存");
    CHECK(uses.size() == 5 && uses[4].line == 13 && uses[4].name == "取网页");
    CHECK(FindSymbolUses("版本号 ＝ 1\n", names).empty());
    CHECK(FindSymbolUses("", names).empty());
}

void TestHeader() {
    CHECK(CheckModuleHeader("CNWTEPRG").empty());
    CHECK(CheckModuleHeader("WTLEPRG0").find("密码") != std::string::npos);
    CHECK(!CheckModuleHeader("MZ").empty());
    CHECK(!CheckModuleHeader("").empty());
}

}  // namespace

int main() {
    SetConsoleOutputCP(CP_UTF8);
    TestUses();
    TestHeader();
    return Failures();
}
