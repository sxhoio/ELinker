#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "ide/record_store.h"
#include "ide/records.h"

// 常量、图片和声音记录的原始格式。不接触 IDE，可以在任意线程使用。
//
//   2 字节标志，名称和备注（各以 0 结尾），然后：
//   常量：1 字节类型。0x16 空，0x17 双精度小数，0x18 逻辑（2 字节，真是 FFFF），0x19 日期（OLE 日期），
//         0x1A 文本（4 字节长度，内容，结尾的 0；长度包括这个 0）
//   图片、声音：4 字节长度，文件内容。图片组也是这样，内容以“MITL”开头，后面是透明色和系统图像列表的存储格式。
namespace record_format {

constexpr std::uint16_t kInvalidValue = 0x01;  // 常量的值 IDE 不认识，存的是原文
constexpr std::uint16_t kPublic = 0x02;
constexpr std::uint16_t kHidden = 0x04;        // 模块带来的，不显示在页里
constexpr std::uint16_t kLongText = 0x10;

// 一条记录，GBK 原始字节。
struct Record {
    std::uint16_t flags = 0;
    std::string name;
    std::string comment;
    std::string body;  // 名称和备注后面的全部内容
};

// 格式和上面说的不同时返回 false。
bool Split(project::PageType type, std::string_view content, Record& record);
std::string Join(const Record& record);

// 常量的类型和值。换行原样是 \r\n，文本是 GBK。
records::Type TypeOf(const Record& constant);
std::string ValueOf(const Record& constant);
// 填入类型和值，text 类型的 value 是 GBK 原文，其他是易语言的写法。值不对时返回原因（UTF-8）。
std::string SetValue(records::Type type, const std::string& value, Record& constant);

// 常量页里长文本写成“<文本长度: N>”，IDE 的 N 是 GBK 字节数。把它换成字数（换行算 1），和 read_constants 一致。
// page 是整页文本（UTF-8，换行 \n），constants 是全部常量记录。只改给调用者看的文字，hash 和写入要用原文。
// 同名的按先后对应；行数和记录数对不上的名称保持原样。返回长文本所在的行号 → 它在 constants 里的下标。
std::map<int, std::size_t> ShowTextLengths(std::string& page, const std::vector<project::Record>& constants);

// 图片和声音里的文件。
std::string_view FileOf(const Record& resource);
void SetFile(std::string_view file, Record& resource);
// 按文件头识别格式。
const char* FormatOf(std::string_view file);

}  // namespace record_format
