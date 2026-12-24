#pragma once

#include <windows.h>

#include <string>
#include <string_view>
#include <vector>

// 静态编译时 IDE 启动的链接器。这里让几个易语言同时链接时互不影响。命令行都是系统代码页编码。
namespace compile {

// 这条命令行是不是链接器在生成 output。链接后动作和其他程序都不是。
bool IsLinker(std::string_view command, std::string_view output);

// 给链接器用的环境变量：和当前进程的相同，只把 TEMP 和 TMP 换成 output 所在的目录，那是这次编译专用的。
// 格式是 CreateProcess 要的 Unicode 环境块。目录太长、链接器用不了时返回空，这时沿用原来的。
//
// VC6 的链接器在 %TEMP% 下用固定的名字（lnk2、lnk3）放中间文件，两个链接器共用一个目录就会抢同一个文件，
// 报 CVT1108、LNK1123。
std::wstring LinkerEnvironment(std::string_view output);

// 链接期间不让别的程序改写用到的静态库，析构时放开。
//
// 有的支持库（例如扩展界面）在 IDE 启动后第一次静态编译时，会把自己的静态库重写一遍，内容和原来一样。
// 写的那一瞬间别人打不开这个文件，另一个易语言的链接器就报 LNK1104。占住以后它写不了，会接着用现有的文件。
class HeldLibraries {
public:
    HeldLibraries() = default;
    ~HeldLibraries();
    HeldLibraries(const HeldLibraries&) = delete;
    HeldLibraries& operator=(const HeldLibraries&) = delete;

    // 占住 command 里写了完整路径的静态库。正有人在写就等它写完，通常不到 1 毫秒，最多等 2 秒。
    void Hold(std::string_view command);

private:
    std::vector<HANDLE> files_;
};

}  // namespace compile
