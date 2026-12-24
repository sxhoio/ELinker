#pragma once

#include <windows.h>

#include <cstdint>
#include <memory>
#include <string>

#include "compile/compile.h"

namespace compile {

// 编译的输出文件。先写进输出目录下的临时目录，确认有效后再换到最终位置，用户原有的文件在那之前不受影响。
//
// 临时目录放在输出目录里：同一个磁盘上改名是一步完成的；用户给工程目录设的杀毒软件信任也继续有效。
class OutputFile {
public:
    // 检查 path 能不能写，并建好临时目录。不行就抛 Error，此时磁盘没有任何变化。
    // 另一个易语言正在编译到同一个文件时也不行，不管两边的路径怎么写。
    OutputFile(const std::wstring& path, Target target);
    ~OutputFile();  // 删除临时目录和里面的一切
    OutputFile(const OutputFile&) = delete;
    OutputFile& operator=(const OutputFile&) = delete;

    const std::wstring& path() const { return path_; }
    // 交给 IDE 的临时文件路径，系统代码页编码。文件名和最终的一样，因为 DLL 会把它写进文件里。
    const std::string& temporary_path() const { return temporary_ansi_; }

    // 确认临时文件完整有效，换到最终位置，返回文件大小。不行就抛 Error，原有的文件保持不变。
    std::uint64_t Commit();

private:
    struct CloseClaim {
        void operator()(void* claim) const { CloseHandle(claim); }
    };

    const Target target_;
    std::unique_ptr<void, CloseClaim> claim_;  // 占住 path_，别的易语言这时不能编译到它。进程退出时系统会放开
    std::wstring path_;
    std::wstring directory_;
    std::wstring temporary_;
    std::string temporary_ansi_;
};

}  // namespace compile
