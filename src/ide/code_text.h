#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "ide/page_writer.h"

// 对页文本的纯文字处理，不接触 IDE，可以在任意线程使用。
// 除了 SameCode 和 Unmask，文本都是 UTF-8、以 \n 分行；行号从 1 数起。
namespace code_text {

// 一个声明：子程序、程序集、程序集变量、数据类型、DLL 命令、全局变量、常量、图片或声音。
struct Item {
    std::string_view name;
    std::string_view line;  // 声明所在的那一行
    int first_line;
    int last_line;          // 含；不算末尾的空行
    bool is_sub;
};

std::vector<Item> Items(std::string_view text);
// 按 \n 切开。末尾的换行后面不算一行，所以空文本是 0 行。
std::vector<std::string_view> Lines(std::string_view text);

// 通配符匹配，* 代表任意多个字符，? 代表一个字符。不区分英文大小写。
bool MatchWildcard(std::string_view pattern, std::string_view name);
// 英文字母转成小写，其他字符不变，长度也不变。
std::string AsciiLower(std::string_view text);

// 两段代码是不是同一回事。行首行尾的空格、空行、声明行里逗号旁的空格由 IDE 重新排版，不算差异；
// 屏蔽的“判断开始”IDE 会输出成“.判断开始断 (…)”，和“.' 判断开始 (…)”也算相同。
// 对 UTF-8 和 GBK 都适用，换行是 \n 或 \r\n 都行。
bool SameCode(std::string_view a, std::string_view b);
// 第一处不同在两段代码里的行号，用来说明差异。没有对应的行时是 0。
struct Difference {
    int line_a = 0;
    int line_b = 0;
};
Difference FirstDifference(std::string_view a, std::string_view b);

// IDE 把屏蔽的“判断开始”输出成“.判断开始断 (…)”，换成正常的“.' 判断开始 (…)”。只换缩进后以它开头的行，
// 也就是语句行；注释和文本常量里的同样文字不动。行数、缩进和换行符不变。UTF-8 和 GBK 都可以。
std::string ShowMaskedSwitch(std::string_view text);

// 被屏蔽的流程语句去掉行首行尾空格和屏蔽后的写法，没有屏蔽时返回空。UTF-8 和 GBK 都可以。
std::string Unmask(std::string_view line);

// 比较修改前后的整页文本，得出最小的声明块改动，并转成 GBK。
// 有任何一处不能写入就返回原因，说明是第几行；可以写入时返回空。
std::string PlanChange(project::PageType type, std::string_view old_text, std::string_view new_text,
                       project::PageChange& change);

}  // namespace code_text
