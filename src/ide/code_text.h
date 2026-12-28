#pragma once

#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ide/page_writer.h"

// 对页文本的纯文字处理，不接触 IDE，可以在任意线程使用。
// 除了注明两种编码都可以的，文本都是 UTF-8、以 \n 分行；行号从 1 数起。
namespace code_text {

// 一个声明：子程序、程序集、程序集变量、数据类型、DLL 命令、全局变量、常量、图片或声音。
struct Item {
    std::string_view name;
    std::string_view line;  // 声明所在的那一行
    int first_line;
    int last_line;          // 含；不算末尾的空行，但没有语句的子程序要算上声明后面的那一个，它是分隔
    bool is_sub;
};

std::vector<Item> Items(std::string_view text);
// 按 \n 切开。末尾的换行后面不算一行，所以空文本是 0 行。
std::vector<std::string_view> Lines(std::string_view text);

// 通配符匹配，* 代表任意多个字符，? 代表一个字符。不区分英文大小写。
bool MatchWildcard(std::string_view pattern, std::string_view name);
// 英文字母转成小写，其他字符不变，长度也不变。
std::string AsciiLower(std::string_view text);

// 两段代码是不是同一回事。行首行尾的空格、声明行里逗号旁的空格由 IDE 重新排版，不算差异；
// 屏蔽的“判断开始”IDE 会输出成“.判断开始断 (…)”，和“.' 判断开始 (…)”也算相同。
// 子程序的语句里，空行也是内容，多一行少一行都算差异。只有这些空行不算：
//   1. 变量和语句之间、子程序和子程序之间各一个，这是分隔，写不写都行；
//   2. 声明、参数、变量、数据类型成员之间的，IDE 输出文本时没有这些空行；
//   3. IDE 规定必须有的：没有语句的子程序里，“如果”和“否则”、“否则”和“如果结束”、“判断”和下一个分支、
//      “默认”和“判断结束”之间，“如果结束”“如果真结束”“判断结束”后面直接是外层的下一个分支、结束或子程序结尾时。
//      少写了 IDE 会补上。
// 对 UTF-8 和 GBK 都适用，换行是 \n 或 \r\n 都行。
bool SameCode(std::string_view a, std::string_view b);
// 第一处不同在两段代码里的行号，用来说明差异。没有对应的行时是 0。有别的不同时不说空行。
struct Difference {
    int line_a = 0;
    int line_b = 0;
};
Difference FirstDifference(std::string_view a, std::string_view b);

// 一行语句，去掉了换行符、缩进和行尾空格，空行是空串。line 是它在整段文本里的行号。
struct BodyLine {
    std::string text;
    int line = 0;
};
// 每个子程序的语句行，不含分隔用的空行。complete 为真时补上 IDE 规定必须有的空行。
std::vector<std::vector<BodyLine>> Bodies(std::string_view text, bool complete);

// IDE 把屏蔽的“判断开始”输出成“.判断开始断 (…)”，换成正常的“.' 判断开始 (…)”。只换缩进后以它开头的行，
// 也就是语句行；注释和文本常量里的同样文字不动。行数、缩进和换行符不变。UTF-8 和 GBK 都可以。
std::string ShowMaskedSwitch(std::string_view text);

// 被屏蔽的流程语句去掉行首行尾空格和屏蔽后的写法，没有屏蔽时返回空。UTF-8 和 GBK 都可以。
std::string Unmask(std::string_view line);

// 子程序代码的结构对不对。marks 是代码里每个单元的第一个字节，依次排开。
// 要求流程的开头、分支和结束配对，每个分支里至少有一条语句（空行也算）。IDE 画流程线时认定是这样，不检查，
// 不符合就访问空指针，在写入以后的下一次重画时崩溃。所以拼好的代码放进工程以前都要过这一关。
bool IsSoundCode(std::string_view marks);

// 语句开头（屏蔽的“.' ”去掉以后）是不是循环、如果、判断这些成块的流程语句。line 是 UTF-8。
bool IsBlockStatement(std::string_view line);

// 把 new_text 里这次改动的行（old_text 里没有一模一样的行）在文本字面量和注释以外的全角空格换成半角空格：
// IDE 本来就会改掉它们，先换好，dry_run 和实际写入才一致。行首的按流程结构缩进，行尾的去掉，
// 注释前留两个空格，其他地方留一个。声明行最后的备注不动。引号不配对的行整行不动。
std::string NarrowSpaces(std::string_view old_text, std::string new_text);

// 很长的一行只留第 column 个字（从 0 数起）附近的一段，切掉的地方用“…”表示。
std::string Excerpt(std::string_view line, std::size_t column);

// 按原样查找固定文本。text 用 '\n' 分行，patterns 不能为空、不能含换行。
// 返回：行号（从 1 数起） → 这一行命中了哪几个文本（从 0 数起，从小到大）。
// columns 不为空时，给出每个命中行里最靠前的命中处是第几个字（UTF-8，从 0 数起）。
// 耗时和 text 的长度成正比，一行里命中再多次也一样。
std::map<int, std::vector<int>> FindInLines(std::string_view text, const std::vector<std::string>& patterns,
                                            std::map<int, int>* columns = nullptr);

// 给没有写分隔的子程序补上声明和语句之间的那一个空行。用在整个重写的声明上：省掉分隔时，后面的空行都是内容。
std::string AddGaps(std::string_view text);

// 把第 first 行的空行挪到第 second 行后面，总行数不变。UTF-8 和 GBK 都可以。
std::string MoveBlanks(std::string_view text, const std::vector<std::pair<int, int>>& moves);

// “.程序集 名称, 基类, 公开, 备注”一行拆出来的四项（UTF-8）。
struct AssemblyHead {
    std::string name;
    std::string base;
    bool is_public = false;
    std::string remark;
};

// 解析“.程序集”行。strict 为真时检查制表符、控制字符、公开项和 GBK。成功返回空串，否则返回原因（UTF-8）。
std::string ParseAssemblyHead(std::string_view line, AssemblyHead& head, int line_number = 1, bool strict = true);

// 照 IDE 的格式拼出“.程序集”行（不含换行）。gbk 为真时输入和输出都是 GBK，否则为 UTF-8。
std::string FormatAssemblyHead(std::string_view name, std::string_view base, bool is_public, std::string_view remark,
                               bool gbk = false);

// 比较修改前后的整页文本，得出最小的声明块改动，并转成 GBK。
// 分隔用的空行因为插入了别的行而不在原处时，会放回去，记在 change.moved 里，不会变成多出来的空行。
// 有任何一处不能写入就返回原因，说明是第几行；可以写入时返回空。
std::string PlanChange(project::PageType type, std::string_view old_text, std::string_view new_text,
                       project::PageChange& change);

}  // namespace code_text
