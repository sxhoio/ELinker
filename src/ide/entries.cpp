#include "ide/entries.h"

#include <windows.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <utility>

#include "ide/guard.h"
#include "text.h"

namespace entries {
namespace {

template <class Function>
const void* Address(Function function) {
    return reinterpret_cast<const void*>(function);
}

const void* At(std::uintptr_t address) {
    return reinterpret_cast<const void*>(ide_version::Moved(address));
}

// 能不能用只看这张表，不看主程序文件的哈希：加密狗版、学习版的文件各不相同，我们用到的地方一样就能用。
// 所以源码里新写一个主程序的地址，必须同时加到这里和 ide_version.cpp 的表里，这里写 5.95 的机器码。只取和我们有关的字节；绝对地址和跳转距离一般不比较，
// 除非要靠它确认数据的位置，或者区分开头相同的两个函数。

// 检查语句时补丁会改写文字的两处，见 WithOriginalCheck。
const Entry kCheckingCode[] = {
    {"检查语句的实现", At(0x4D8BD9), "55 8B EC 6A FF 68 86 0A 5F 00 64 A1 00 00 00 00 50 64 89 25 00 00 00 00 81 EC 94 02 00 00", 5, 10,
     false, true},
    {"数语句的参数", At(0x4E18E9), "8B 4D 0C 8B 11 83 C2 01 8B 45 0C 89 10", 5, 0, false, true},
};

const Entry kEntries[] = {
    // 一、可以被挂钩。查询、界面、内存和字符串：IDE 自己也从这里进去，经过别人的钩子和用户自己操作时一样。
    // AutoLinker 会挂存成文件、清空错误列表，都转调原函数；InlineAssembler 等会挂屏蔽语句、检查语句文字，
    // 写后核对会兜底，检查语句文字我们只在编译期间挂、编译完就取消；输出一行、跳到代码行也只在编译期间挂。
    {"构造缓冲区", Address(InitBuffer), "8B C1 33 C9 C7 00 ?? ?? ?? ?? C7 40 04", 10},
    {"释放缓冲区", Address(FreeBuffer), "56 8B F1 8B 46 08 50 E8 ?? ?? ?? ?? 33 C0 89 46 08", 6},
    {"追加缓冲区", Address(AppendBuffer), "56 57 8B 7C 24 10 85 FF 7E 3D 8B 71 10 8D 04 3E 50 E8 ?? ?? ?? ?? 85 C0", 6},
    {"构造文本包", Address(InitPackage),
     "55 8B EC 6A FF 68 ?? ?? ?? ?? 64 A1 00 00 00 00 50 64 89 25 00 00 00 00 51 89 4D F0 8B 4D F0 E8 ?? ?? ?? ?? "
     "8B 4D F0", 5},
    {"析构文本包", Address(FreePackage),
     "6A FF 68 ?? ?? ?? ?? 64 A1 00 00 00 00 50 64 89 25 00 00 00 00 83 EC 08 53 56 8B F1 57 89 74 24 0C C7 44 24 "
     "1C 21 00 00 00", 7},
    {"析构子程序", Address(DestroySub),
     "55 8B EC 6A FF 68 ?? ?? ?? ?? 64 A1 00 00 00 00 50 64 89 25 00 00 00 00 51 89 4D F0 C7 45 FC 09 00 00 00", 5},
    {"释放对象", Address(Delete), "FF 74 24 04 E8 EC 06 F7 FF 59 C3", 9},
    {"移出数组", Address(RemoveFromArray), "8B 54 24 04 56 8B F1 57 8B 7C 24 10 8B 46 08 2B C2 2B C7 74 1A 8B 4E 04", 5},
    {"构造字符串", Address(InitString), "A1 ?? ?? ?? ?? 53 8B 5C 24 08 56 8B F1 57 85 DB 89 06", 5},
    {"析构字符串", Address(FreeString), "56 8B F1 8B 06 8D 48 F4 3B 0D ?? ?? ?? ?? 74 18 83 C0 F4", 5},
    {"取语句长度", Address(GetStatementSize),
     "56 8B 74 24 08 8A 06 50 E8 ?? ?? ?? ?? 83 C4 04 85 C0 75 07 B8 01 00 00 00 5E C3 57 8D 7E 01", 5},
    {"检查名称", Address(IsValidName), "8B 44 24 08 53 8B 5C 24 08 55 56 57 85 C0 74 02 89 18", 5},
    {"查找数据类型", Address(FindTypeEntry),
     "83 EC 0C 53 8B 5C 24 14 55 56 57 8B E9 53 89 6C 24 1C E8 ?? ?? ?? ?? 83 C4 04 83 F8 01 0F 84", 8},
    {"查工程类型", At(0x4670C0), "53 56 57 8B D9 E8 ?? ?? ?? ?? 8B F0 85 F6 74 34 8B 7C 24 10", 5},
    {"能不能有窗口", At(0x467110), "6A 00 E8 A9 FF FF FF C3", 7},
    {"选择行", Address(SelectRows),
     "83 EC 0C 8B 44 24 10 53 56 57 8B F9 50 89 7C 24 10 E8 ?? ?? ?? ?? 8B 4C 24 20", 7},
    {"清除选区", Address(ClearSelection),
     "64 A1 00 00 00 00 6A FF 68 ?? ?? ?? ?? 50 8B 44 24 14 64 89 25 00 00 00 00 83 EC 28", 6},
    {"校正光标", Address(FixCaret), "53 8B 5C 24 08 56 8B F1 57 8B 7E 74 85 FF 7C 09 E8 ?? ?? ?? ?? 3B F8 7C 11", 5},
    {"移动光标", Address(MoveCaret),
     "6A FF 68 ?? ?? ?? ?? 64 A1 00 00 00 00 50 64 89 25 00 00 00 00 81 EC 90 00 00 00 8B 84 24 A0 00 00 00", 7},
    {"取滚动位置", Address(GetScroll), "56 8B F1 57 8B 7C 24 0C 8B 46 6C 57 83 F8 01 75 17 E8 ?? ?? ?? ?? 85 C0", 8},
    {"滚动到行", Address(ScrollToRow), "83 EC 10 53 8B 5C 24 18 56 57 8B F1 53 E8 ?? ?? ?? ?? 8B F8 85 FF 75 0E", 8},
    {"创建页", Address(CreatePage),
     "64 A1 00 00 00 00 6A FF 68 ?? ?? ?? ?? 50 64 89 25 00 00 00 00 53 8B D9 55 56 57 8B 8B 50 09 00 00 8B 01 FF "
     "50 6C", 6},
    {"设置页标题", Address(SetPageTitle),
     "6A FF 68 ?? ?? ?? ?? 64 A1 00 00 00 00 50 64 89 25 00 00 00 00 51 A1 ?? ?? ?? ?? 56 89 44 24 04 8B 74 24 18", 7},
    {"刷新页标题", At(0x46DA10), "51 56 8B F1 8B 8E 50 09 00 00 8B 01 FF 50 54 85 C0", 10},
    {"重建菜单", At(0x51D690), "51 56 8B F1 8D 44 24 04 8B 4E 4C 50 83 C1 14 E8 ?? ?? ?? ??", 8},
    {"输出一行", At(0x473EC0),
     "55 8B EC 6A FF 68 ?? ?? ?? ?? 64 A1 00 00 00 00 50 64 89 25 00 00 00 00 83 EC 08 53 56 57 8B F9 B8 01 00 "
     "00 00 39 87 04 0A 00 00", 5, 16},
    {"跳到代码行", At(0x4D0FE0), "51 8B 44 24 08 56 8B F1 33 C9 85 C0 89 4C 24 04", 5},
    {"清空错误列表", Address(ClearErrors), "56 6A FF 8B F1 6A 00 E8 ?? ?? ?? ?? 8D 4E 14 E8 ?? ?? ?? ?? 5E C3", 5},
    {"内存导出", Address(SerializeProject),
     "6A FF 68 ?? ?? ?? ?? 64 A1 00 00 00 00 50 64 89 25 00 00 00 00 83 EC 78 56", 7},
    {"存成文件", Address(SaveProject),
     "55 8B EC 6A FF 68 ?? ?? ?? ?? 64 A1 00 00 00 00 50 64 89 25 00 00 00 00 81 EC A8 00 00 00 53 56 8B D9", 5},
    {"宿主命令", Address(RunHostCommand), "55 8B EC 8B 81 A4 08 00 00 53 85 C0 74 0A B8 01 00 00 00", 9},
    {"屏蔽语句", Address(MaskStatements),
     "6A FF 68 ?? ?? ?? ?? 64 A1 00 00 00 00 50 64 89 25 00 00 00 00 83 EC 44 57", 7},
    {"检查语句文字", Address(CheckText),
     "64 A1 00 00 00 00 6A FF 68 ?? ?? ?? ?? 50 64 89 25 00 00 00 00 53 56 57 8B 7C 24 30", 6},
    // 二、不可以，下面几组都是。这一组会改工程的内容或撤销记录，别人的钩子多做一步，就可能丢代码，撤销也不能复原。
    {"解析文本", Address(ParseText),
     "8B 44 24 04 C7 05 ?? ?? ?? ?? 01 00 00 00 50 E8 ?? ?? ?? ?? C7 05 ?? ?? ?? ?? 00 00 00 00"},
    {"追加记录", Address(AppendRecords), "83 EC 08 53 55 8B 6C 24 1C 56 85 ED 8B D9 0F 84 ?? ?? ?? ?? 8B 74 24 18"},
    {"替换选区", Address(ReplaceSelection),
     "6A FF 68 ?? ?? ?? ?? 64 A1 00 00 00 00 50 64 89 25 00 00 00 00 81 EC 4C 01 00 00 53 8B D9"},
    {"插入空数据类型", Address(InsertDataType),
     "51 56 6A 00 6A 00 8D 44 24 0C 6A 00 8B F1 50 6A 00 8B 4E 74 6A 00 6A 00 6A 00 51 8B CE C7 44 24 28 FF "
     "FF FF FF E8 86 7D FF FF"},
    {"插入空 DLL 命令", Address(InsertDllCommand),
     "51 56 6A 00 6A 00 8D 44 24 0C 6A 00 8B F1 50 6A 00 8B 4E 74 6A 00 6A 00 6A 00 51 8B CE C7 44 24 28 FF "
     "FF FF FF E8 A6 7C FF FF"},
    {"检查语句", Address(CheckStatement),
     "64 A1 00 00 00 00 6A FF 68 ?? ?? ?? ?? 50 64 89 25 00 00 00 00 83 EC 14 8D 44 24 04 8D 54 24 0C 53 55 56 8B 5C "
     "24 30"},
    {"替换语句", Address(ReplaceStatement),
     "6A FF 68 ?? ?? ?? ?? 64 A1 00 00 00 00 50 64 89 25 00 00 00 00 81 EC BC 03 00 00 8B 8C 24 D8 03 00 00 53"},
    {"重建索引", Address(RebuildIndexes),
     "6A FF 68 ?? ?? ?? ?? 64 A1 00 00 00 00 50 64 89 25 00 00 00 00 83 EC 24 53 55 8B E9"},
    {"改对象名称", Address(SetObjectName),
     "6A FF 68 ?? ?? ?? ?? 64 A1 00 00 00 00 50 64 89 25 00 00 00 00 51 A1 ?? ?? ?? ?? 53 55 56 57 89 44 24 10 8B 6C 24 "
     "24 8B 5C 24 2C"},
    {"改变量名称", Address(SetVarNameEntry),
     "64 A1 00 00 00 00 6A FF 68 ?? ?? ?? ?? 50 64 89 25 00 00 00 00 53 56 8B 74 24 1C 57 8B 7C 24 28 6A 00 6A 00 57 8B "
     "CE E8 ?? ?? ?? ?? 85 C0 0F 84 ?? ?? ?? ?? 8B 16 50 8B CE FF 52 14"},
    {"改失效编号的名称", Address(SetLostName),
     "51 8B 44 24 08 53 55 89 4C 24 08 8B 49 0C 56 57 50 81 C1 F4 02 00 00"},
    {"改记录名称", Address(SetRecordName),
     "8B 44 24 04 53 57 6A 00 6A 00 8B F9 50 E8 ?? ?? ?? ?? 8B D8 85 DB 74 36 8B 17 55 56 53 8B CF FF 52 14"},
    {"改对照表里的名称", Address(SetLostNameQuietly), "8B 44 24 08 83 EC 14 85 C0 53 55 56 57 8B F9 0F 84"},
    {"设置变量类型", Address(SetVarType), "83 EC 14 8B 44 24 24 8B 4C 24 1C 6A 00 6A 00 50 E8 ?? ?? ?? ?? 85 C0 89 44 24 00 0F 84"},
    {"设置返回类型", Address(SetReturnType), "8B 44 24 04 83 EC 18 83 F8 34 74 41 3D AF 02 00 00"},
    {"设置类基类", Address(SetBaseClass),
     "51 53 8B 5C 24 14 56 8B 74 24 10 8B 46 44 3B C3 0F 84 ?? ?? ?? ?? 83 3D 5C 62 67 00 FF"},
    {"开始撤销事务", Address(BeginUndo),
     "53 55 56 8B F1 57 8D 7E 20 8B CF E8 ?? ?? ?? ?? 6A 01 8B CF C7 46 34 00 00 00 00"},
    {"提交撤销事务", Address(CommitUndo),
     "53 55 56 8B F1 57 8B 46 04 83 F8 FF 0F 84 ?? ?? ?? ?? 3B 46 30 75 0E 8B CE"},
    {"撤销一步", Address(StepUndo),
     "64 A1 00 00 00 00 6A FF 68 ?? ?? ?? ?? 50 64 89 25 00 00 00 00 81 EC E0 00 00 00 53 55 56 8B B4 24 FC"},
    {"改组件文字", At(0x510E10),
     "6A FF 68 ?? ?? ?? ?? 64 A1 00 00 00 00 50 64 89 25 00 00 00 00 51 8B 0D 5C 62 67 00"},
    {"改组件位置", At(0x511520),
     "A1 5C 62 67 00 53 55 56 83 F8 FF 57 0F 84 ?? ?? ?? ?? 8B 44 24 18 85 C0 0F 84 ?? ?? ?? ?? 8B 5C 24 1C"},
    {"改组件状态", At(0x511280),
     "A1 5C 62 67 00 53 55 56 83 F8 FF 57 0F 84 ?? ?? ?? ?? 8B 44 24 18 85 C0 0F 84 ?? ?? ?? ?? 8B 6C 24 1C"},
    {"改组件停留顺序", At(0x511410), "A1 5C 62 67 00 53 55 56 83 F8 FF 57 0F 84 ?? ?? ?? ?? 8B 6C 24 18"},
    {"改组件鼠标指针", At(0x5110F0), "A1 5C 62 67 00 83 EC 08 83 F8 FF 53 55 56 57 0F 84 ?? ?? ?? ??"},
    {"删除一条记录", At(0x4E6D40), "56 57 8B 7C 24 0C 6A 00 6A 00 8B F1 57 E8 ?? ?? ?? ?? 85 C0"},
    {"删除多条记录", At(0x4E6D80), "83 EC 14 53 8B 5C 24 1C 55 56 8B 71 04 57 3B DE"},
    {"插入多条记录", At(0x4E7220), "83 EC 08 53 55 56 57 8B 7C 24 28 8B E9 85 FF 0F 84 ?? ?? ?? ??"},
    {"删除记录里的字节", At(0x4E6EE0), "56 8B F1 8B 46 18 85 C0 75 04 33 C9 EB 03 8B 4E 10 8B 46 04 85 C0 74 26"},
    {"插入记录里的字节", At(0x4E6F30), "56 8B F1 8B 46 18 85 C0 75 04 33 C9 EB 03 8B 4E 10 8B 46 04 85 C0 74 2B"},
    {"插入窗口", At(0x50EA70),
     "6A FF 68 ?? ?? ?? ?? 64 A1 00 00 00 00 50 64 89 25 00 00 00 00 83 EC 28 53 55 56 57 8B E9"},
    {"新建事件子程序", At(0x5107E0),
     "6A FF 68 ?? ?? ?? ?? 64 A1 00 00 00 00 50 64 89 25 00 00 00 00 83 EC 3C A1 ?? ?? ?? ?? 53 55 56 57"},
    {"记下将要删除的记录", At(0x50E210),
     "64 A1 00 00 00 00 6A FF 68 ?? ?? ?? ?? 50 A1 5C 62 67 00 64 89 25 00 00 00 00 83 EC 14 83 F8 FF 0F 84 "
     "?? ?? ?? ?? 53 56 57 8D 4C 24 0C E8 ?? ?? ?? ?? 8B 44 24 34"},
    {"记下将要插入的记录", At(0x50F370),
     "64 A1 00 00 00 00 6A FF 68 ?? ?? ?? ?? 50 A1 5C 62 67 00 64 89 25 00 00 00 00 83 EC 14 83 F8 FF 56 0F "
     "84 ?? ?? ?? ?? 8B 74 24 38 85 F6 0F 8E ?? ?? ?? ?? 57 8D 4C 24 08 E8 03 25 F8 FF"},
    {"删除窗口", At(0x4E9E60), "51 53 8B 5C 24 0C 57 8D 44 24 10 6A 00 50 8B F9"},
    {"放弃撤销事务", At(0x50BF00), "56 8B F1 8B 46 04 C7 46 34 00 00 00 00 83 F8 FF"},
    {"并入文本包", At(0x4AA570), "83 EC 20 53 55 8B 6C 24 30 56 57 8B 7C 24 34 6A 00"},
    {"设置撤销视图", At(0x50BE10), "8B 41 30 83 C1 20 85 C0 75 04 33 C0 EB 03 8B 41 08"},
    {"记下将要删除的程序集", At(0x50EFB0),
     "55 8B EC 6A FF 68 ?? ?? ?? ?? 64 A1 00 00 00 00 50 64 89 25 00 00 00 00 83 EC 78 A1 5C 62 67 00"},
    {"删除程序集", At(0x4E9220), "56 57 8B 7C 24 0C 8D 44 24 0C 6A 00 50 8B F1 57"},
    {"替换字节", At(0x50C440), "A1 5C 62 67 00 83 EC 18 83 F8 FF 53 8B 5C 24 20"},
    {"删除缓冲区字节", At(0x4922F0), "53 55 56 8B 74 24 10 83 FE FF 8B E9 75 21 8B 45 10"},
    // 读出来的代码、写完以后的核对都靠这几个，内容被钩子改了，丢了代码也发现不了。
    {"取行数", Address(GetRowCount), "83 EC 10 51 8D 4C 24 04 E8 ?? ?? ?? ?? 8D 4C 24 00"},
    {"行转文本", Address(FormatRows),
     "55 8B EC 6A FF 68 ?? ?? ?? ?? 64 A1 00 00 00 00 50 64 89 25 00 00 00 00 83 EC 24 53 8B 5D 0C"},
    {"取语句文字", Address(GetStatementText), "53 8B 5C 24 0C 56 8B F1 57 8B CB E8 ?? ?? ?? ?? 8B 86 CC 00 00 00"},
    {"导出一条记录", At(0x4E7060),
     "64 A1 00 00 00 00 6A FF 68 ?? ?? ?? ?? 50 8B 44 24 14 64 89 25 00 00 00 00 83 EC 20 C7 40 10 00 00 00 "
     "00"},
    {"导出多条记录", At(0x4E6F80),
     "64 A1 00 00 00 00 6A FF 68 ?? ?? ?? ?? 50 64 89 25 00 00 00 00 83 EC 20 53 8B 5C 24 38"},
    // 这几个我们自己要挂，挂上就不取消。别人后来取消它的钩子时，会把我们的也去掉，撤销窗口的改动就会出错。
    {"是不是组件", At(0x475C60), "51 53 55 8B 6C 24 10 56 85 ED 57 8B F1 0F 84 ?? ?? ?? ?? 55"},
    {"撤销记录改动", At(0x50C190),
     "64 A1 00 00 00 00 6A FF 68 ?? ?? ?? ?? 50 64 89 25 00 00 00 00 83 EC 14 53 8B 5C 24 30"},
    {"重做记录改动", At(0x50C2C0), "51 8B 54 24 10 55 33 ED 56 3B D5 89 4C 24 08 74 03"},
    // 用到它们的文件里还有一道核对，开头变了就拒绝执行，在这里放行也用不了。
    {"复制字符串", Address(CopyString), "56 8B F1 8B 4C 24 08 8B 01 83 78 F4 00 7C 0E 89 06"},
    {"字符串赋值", Address(AssignString), "56 57 8B 7C 24 0C 8B F1 8B 0E 8B 07 3B C8 74 39 83 79 F4 00"},
    {"字符串赋文字", At(0x5BC5AA),
     "56 57 8B 7C 24 0C 8B F1 85 FF 75 04 33 C0 EB 07 57 FF 15 ?? ?? ?? ?? 57 50 8B CE E8 ?? ?? ?? ?? 8B C6 "
     "5F 5E C2 04 00"},
    {"刷新打开的页", Address(RefreshEditors), "83 EC 08 8B 81 58 04 00 00 53 48 57 8B 7C 24 14 89 4C 24 08"},
    {"刷新属性表", Address(RefreshPropertyPane),
     "64 A1 00 00 00 00 6A FF 68 ?? ?? ?? ?? 50 64 89 25 00 00 00 00 83 EC 0C 53 55 56 8B 74 24 28 8B D9"},
    {"刷新程序树", Address(MarkTreeChanged), "8B 89 4C 09 00 00 E9"},
    {"刷新编辑器", At(0x4CA1A0), "53 56 57 8B F9 8B 07 FF 90 ?? ?? ?? ?? 8B 4F 1C 6A 00 6A 00"},
    {"关闭页", At(0x409950),
     "6A FF 68 ?? ?? ?? ?? 64 A1 00 00 00 00 50 64 89 25 00 00 00 00 83 EC 18 53 55 8B E9 56 57"},
    {"重建设计器", At(0x515E50),
     "6A FF 68 ?? ?? ?? ?? 64 A1 00 00 00 00 50 64 89 25 00 00 00 00 81 EC 90 00 00 00 53"},
    {"同步组件位置", At(0x5193E0), "83 EC 28 53 55 56 33 ED 57 8B D9 89 6C 24 10 E8 ?? ?? ?? ??"},
    {"调整组件次序", At(0x51D6E0), "57 8B F9 8B 4C 24 08 8D 44 24 08 50 51 8B CF E8 ?? ?? ?? ??"},
    {"取菜单高度", At(0x51D630), "8B 89 90 00 00 00 6A 00 6A 00 68 85 83 00 00 8B 41 1C"},
    {"匹配事件", At(0x4EF050), "6A FF 68 ?? ?? ?? ?? 64 A1 00 00 00 00 50 64 89 25 00 00 00 00 83 EC 1C 53 55 8B E9"},
    {"取代码单元长度", At(0x4EE210), "56 8B 74 24 08 8A 06 50 E8 ?? ?? ?? ?? 83 C4 04 85 C0 75 09"},
    // 三、不调用，只确认引用这个地址的指令和预期相同，从而确认数据、返回地址的位置。
    {"宿主对象", At(0x401C1E), "B9 E0 56 67 00 E8 ?? ?? ?? ?? B8 01 00 00 00"},
    {"工程对象", At(0x401C73), "B9 A0 57 67 00 8B 42 08 50"},
    {"主框架指针", At(0x4D0334), "A1 2C 60 67 00 05 B4 08 00 00 50"},
    {"主框架里的当前设计器", At(0x51D7A8), "A1 2C 60 67 00 39 B0 A8 08 00 00"},
    {"编辑器列表", At(0x4CA1EF), "8B 0D 34 5B 67 00 8B 0C B1 3B CF"},
    {"编辑器个数", At(0x4CA1E1), "A1 38 5B 67 00 33 F6 8D 58 FF"},
    {"当前编辑器", At(0x4FE9C3), "8B 0D 44 5B 67 00 E8 ?? ?? ?? ?? 5F 5E"},
    {"文档模板", At(0x48D95F), "A1 30 60 67 00 8B 40 64"},
    {"工程类型", At(0x4908D6), "A1 B8 57 67 00 50 E8 ?? ?? ?? ?? 83 C4 04"},
    {"预设的输出文件名", At(0x43105F), "8B 55 0C 8B 02 8B 48 F8 85 C9 75 0E 8D 8E 04 04 00 00 51"},
    {"是否列出支持库文件", At(0x475123), "39 3D AC 56 67 00 0F 85 ?? ?? ?? ??"},
    {"静态编译标志", At(0x41D954), "A1 90 61 67 00 C1 EF 10 4F 85 C0"},
    {"易包编译标志", At(0x4187F1), "A1 5C 61 67 00 64 89 25 00 00 00 00 56 8B F1"},
    {"正在解析标志", At(0x4D59B4), "C7 05 60 26 68 00 01 00 00 00 50"},
    {"安静检查标志", At(0x4D02D4), "8B 1D 94 61 67 00 51 8B 4C 24 40 52"},
    {"正在导出标志", At(0x4592BE), "C7 05 4C 53 67 00 01 00 00 00 8B 11"},
    {"撤销事务标志", At(0x50E21E), "A1 5C 62 67 00"},
    {"撤销位置", At(0x4AE071), "8B 0D 60 62 67 00 33 C0 85 C9 0F 9E C0"},
    {"撤销对象", At(0x4AE18D), "B9 58 62 67 00 50 68 ?? ?? ?? ??"},
    {"名称输入方式", At(0x446E8E), "A0 5C 55 67 00 33 C9 3C 3B"},
    {"支持库列表", At(0x462A3E), "8B 15 68 5B 67 00 8B 34 9A"},
    {"支持库列表长度", At(0x50665F), "A1 88 5B 67 00 C1 E8 02"},
    {"支持库文件名列表", At(0x524608), "8B 15 54 5B 67 00 0F BF CE 8D 04 8A"},
    {"窗口记录集合的虚表", At(0x4E70E4), "BD 5C 7A 5F 00 33 DB 89 6C 24 10 89 5C 24 14"},
    {"常量记录集合的虚表", At(0x40EBA6), "C7 01 8C 7B 5F 00 8B 45 FC 8B E5 5D"},
    {"新窗口的默认宽度", At(0x4F0786), "8B 0D A4 55 67 00 51 8D 4C 24 28"},
    {"新窗口的默认高度", At(0x4F0796), "8B 15 A8 55 67 00 8D 4C 24 24 52"},
    {"通用事件表", At(0x4EF1D8), "BF A8 DD 66 00 8B 07 50 53"},
    {"通用事件个数", At(0x4EF1ED), "A1 98 DE 66 00 46 83 C7 14 3B F0"},
    {"快捷键列表函数", At(0x442E46), "FF 15 E0 5F 67 00 8B 08"},
    {"待显示的提示", At(0x47800E), "B9 38 60 67 00 C6 45 FC 02"},
    {"撤销记录上限", At(0x50C079), "8B 2D 44 55 67 00 85 ED 7E 6F 3B FD"},
    {"窗口预览标志", At(0x517365), "A3 84 5F 67 00 E8 ?? ?? ?? ?? EB 26"},
    {"错误列表", At(0x4D02B9), "B9 A0 61 67 00 E8 2D 69 FB FF"},
    {"改名是否带上事件子程序", At(0x51813A), "83 3D 50 55 67 00 01 75 3B"},
    {"转发消息的返回地址", At(0x5BE063),
     "FF 75 14 FF 75 10 FF 75 0C 57 FF 75 E8 FF 15 ?? ?? ?? ?? 89 45 EC E9 ?? ?? ?? ??"},
    {"派发消息的返回地址", At(0x5C18DD),
     "56 8B F1 33 C0 57 50 8D 7E 30 50 50 57 FF 15 ?? ?? ?? ?? 85 C0 74 26 81 7E 34 6A 03 00 00 74 1A 8B 06 "
     "57 8B CE FF 50 58 85 C0 75 0E 57 FF 15 ?? ?? ?? ?? 57 FF 15 ?? ?? ?? ?? 6A 01 58 5F 5E", 0, 0, true},
    {"取消息的返回地址", At(0x47DC0B), "8B 06 8B CE FF 50 5C 85 C0 74 2D"},
    // 四、只在打了增强补丁的 e.exe 上核对。有的插件会挂这里，没打补丁时不影响我们，不能因此停用。
    kCheckingCode[0],
    kCheckingCode[1],
    // 调用检查语句实现的唯一一处：补丁要是换成自己的函数，就会改写 AI 写入的语句，写后核对只比行数，看不出来。
    {"检查语句的调用点", At(0x4D02FD), "E8 D7 88 00 00", 0, 0, false, true, true},
};

constexpr unsigned char kCall = 0xE8;
constexpr unsigned char kJump = 0xE9;
constexpr unsigned char kNop = 0x90;
constexpr std::size_t kJumpSize = 5;

bool g_swap_failed = false;  // 见 TakeSwapFailure，只在主线程使用

// 两个十六进制数字。
int Byte(const char* hex) {
    const auto digit = [](char each) { return each <= '9' ? each - '0' : each - 'A' + 10; };
    return digit(hex[0]) * 16 + digit(hex[1]);
}

// code 处是跳转就返回它的目的地，不是就返回空。
const unsigned char* JumpTarget(const unsigned char* code) {
    if (code[0] == kJump) {
        return code + kJumpSize + *reinterpret_cast<const int*>(code + 1);
    }
    if (code[0] == 0xFF && code[1] == 0x25) {  // 目的地放在另一个地址里
        return **reinterpret_cast<const unsigned char* const* const*>(code + 2);
    }
    return nullptr;
}

// address 在不在主程序的文件里，包括补丁新加的部分。
bool InIde(const unsigned char* address) {
    HMODULE module = nullptr;
    return GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                              reinterpret_cast<const wchar_t*>(address), &module) &&
           module == GetModuleHandleW(nullptr);
}

// code 处是调用或者跳转，去的是主程序里的函数。
bool GoesIntoIde(const unsigned char* code) {
    return (code[0] == kCall || code[0] == kJump) && InIde(code + kJumpSize + *reinterpret_cast<const int*>(code + 1));
}

// 开头是补丁写的跳转。
bool IsPatched(const unsigned char* code) {
    return code[0] == kJump && GoesIntoIde(code);
}

// code 处原来是“call [导入表]”，被补丁换成了“call e.exe 里的函数”加一个 nop。
bool IsPatchedCall(const unsigned char* code) {
    return code[0] == kCall && code[kJumpSize] == kNop && GoesIntoIde(code);
}

// 有没有打增强补丁：看主循环里的系统调用是不是换成了 e.exe 里的函数。1.6.0 还不认识补丁，这里有任何改动都停用，
// 所以 1.6.0 能用的 e.exe 一定不会被认成打了补丁。
bool HasPatch(std::span<const Entry> entries) {
    for (Entry entry : entries) {
        const auto matches = [&entry] {
            bool same = false;
            guard::Run([&] { same = Compare(entry) == std::string_view::npos; });  // 别的版本可能没有这么大
            return same;
        };
        if (entry.patched_calls && matches()) {
            entry.patched_calls = false;
            return !matches();
        }
    }
    return false;
}

int PatchSize(const Entry& entry) {
    return entry.patch_size ? entry.patch_size : entry.hook_size;
}

// ---------------------------------------------------------------- 是谁改的

enum class Place { kPlugin, kIde, kNoFile, kNowhere };

struct Target {
    Place place;
    std::string text;  // 给用户看的，插件只写文件名
};

// 从 code 的跳转一路跟下去，看落在哪里。插件可能先跳到自己申请的一小段内存，再从那里跳进它的文件。
Target Follow(const unsigned char* code) {
    const HMODULE ide = GetModuleHandleW(nullptr);
    bool left = false;  // 经过了不属于任何文件的内存，再回到 e.exe 也不是 e.exe 自己改的
    for (int i = 0; i < 8; ++i) {
        const unsigned char* next = nullptr;
        if (guard::Run([&] { next = JumpTarget(code); }) != 0) {
            return {Place::kNowhere, "不存在的内存"};
        }
        if (!next) {
            break;
        }
        code = next;
        HMODULE module = nullptr;
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                reinterpret_cast<const wchar_t*>(code), &module)) {
            left = true;
        } else if (module != ide) {
            wchar_t path[1024];
            const std::wstring_view file(path, GetModuleFileNameW(module, path, 1024));
            return {Place::kPlugin, ToUtf8(file.substr(file.rfind(L'\\') + 1))};
        }
    }
    return left ? Target{Place::kNoFile, "不属于任何文件的内存"} : Target{Place::kIde, "e.exe 自己"};
}

}  // namespace

std::size_t Compare(const Entry& entry) {
    const auto* const code = static_cast<const unsigned char*>(entry.address);
    if (entry.call_site && !GoesIntoIde(code)) {
        return std::string_view::npos;
    }
    const bool hooked = entry.hook_size != 0 && code[0] == kJump;
    const bool patched = hooked && IsPatched(code);
    for (std::size_t i = hooked ? kJumpSize : 0; i * 3 < entry.signature.size(); ++i) {
        // 跳转只占 5 个字节，最后一条指令剩下的部分，挂钩工具会填成 int 3 或 nop，也可能不动它。补丁换掉的更多，只用 nop。
        if (hooked && i < static_cast<std::size_t>(entry.hook_size) && (code[i] == 0xCC || code[i] == kNop)) {
            continue;
        }
        if (patched && i < static_cast<std::size_t>(entry.patch_size) && code[i] == kNop) {
            continue;
        }
        const char* const hex = &entry.signature[i * 3];
        if (entry.patched_calls && entry.signature.substr(i * 3).starts_with("FF 15 ") && IsPatchedCall(code + i)) {
            i += 5;
            continue;
        }
        if (hex[0] != '?' && code[i] != Byte(hex)) {
            return i;
        }
    }
    return std::string_view::npos;
}

CheckResult Check(std::span<const Entry> entries) {
    constexpr int kShown = 8;
    CheckResult result;
    std::string details;
    std::string plugins;
    int count = 0;
    bool in_ide = false;
    bool unknown = false;
    const bool has_patch = HasPatch(entries);
    for (const Entry& entry : entries) {
        if (entry.patched_only && !has_patch) {
            continue;
        }
        const auto* const code = static_cast<const unsigned char*>(entry.address);
        std::size_t at = 0;
        int actual = 0;
        bool jumps = false;
        // 别的版本可能没有这么大，读到不存在的内存不能让 IDE 崩溃。
        const bool readable = guard::Run([&] {
            at = Compare(entry);
            actual = at == std::string_view::npos ? 0 : code[at];
            jumps = JumpTarget(code) != nullptr;
        }) == 0;
        const Target target = jumps ? Follow(code) : Target{};
        const bool same = readable && at == std::string_view::npos;
        if (same && !(jumps && target.place == Place::kNowhere)) {
            if (jumps) {
                result.hooked += (result.hooked.empty() ? "" : "、") + std::string(entry.name) + "（" + target.text + "）";
            }
            continue;
        }
        if (jumps) {
            in_ide |= target.place == Place::kIde;
            unknown |= target.place == Place::kNoFile || target.place == Place::kNowhere;
            const std::string name = "“" + target.text + "”";
            if (target.place == Place::kPlugin && plugins.find(name) == std::string::npos) {
                plugins += name;
            }
        }
        if (++count > kShown) {
            continue;
        }
        char text[160];
        int length = std::snprintf(text, sizeof(text), "%s%s（0x%X）", count > 1 ? "；" : "", entry.name,
                                   static_cast<unsigned>(reinterpret_cast<std::uintptr_t>(entry.address)));
        if (!readable) {
            std::snprintf(text + length, sizeof(text) - length, "读不到");
        } else if (!same) {
            std::snprintf(text + length, sizeof(text) - length, "偏移 %zu 应为 %.2s，实际是 %02X", at, &entry.signature[at * 3], actual);
        }
        details += text;
        if (jumps) {
            details += std::string(same ? "" : "，") + "跳到" + (target.text[0] > 0 ? " " : "") + target.text;  // 英文前空一格
        }
    }
    if (count == 0) {
        return result;
    }
    if (!plugins.empty()) {
        result.problem += "易语言的内部函数被" + plugins + "改过，请在“支持库配置”里取消勾选它（或者带它的插件），再重启易语言。";
    }
    if (unknown) {
        result.problem += "易语言的内部函数被改过，查不出是哪个插件，请在“支持库配置”里先取消勾选其他插件，再重启易语言。";
    }
    if (in_ide) {
        result.problem += "e.exe 文件被改过，请换回原版的 e.exe。";
    }
    if (result.problem.empty()) {
        result.problem = "e.exe 和 ELinker 支持的易语言 5.95、5.93 都不同，可能是别的版本，也可能被改过，请换成这两个版本的 e.exe。";
    }
    result.problem += "还不行就把这段话发给 ELinker 的作者。不符的有 " + std::to_string(count) + " 处：" + details;
    if (count > kShown) {
        result.problem += "；还有 " + std::to_string(count - kShown) + " 处没有列出";
    }
    return result;
}

CheckResult Check() {
    if (GetModuleHandleW(nullptr) != reinterpret_cast<HMODULE>(0x400000)) {
        return {"主程序没有装在 0x400000，不是 ELinker 支持的 e.exe。请把这段话发给 ELinker 的作者", {}};
    }
    return Check(Table());
}

std::span<const Entry> Table() {
    static const auto table = [] {
        auto copy = std::to_array(kEntries);
        std::ranges::transform(copy, copy.begin(), ForThisIde);
        return copy;
    }();
    return table;
}

std::span<const Entry> CheckingCode() {
    static const auto table = [] {
        auto copy = std::to_array(kCheckingCode);
        std::ranges::transform(copy, copy.begin(), ForThisIde);
        return copy;
    }();
    return table;
}

Entry ForThisIde(Entry entry) {
    entry.signature = ide_version::MovedCode(reinterpret_cast<std::uintptr_t>(entry.address), entry.signature);
    return entry;
}

bool Unchanged(std::uintptr_t address_595) {
    const void* const address = At(address_595);
    for (Entry entry : Table()) {
        if (entry.address == address) {
            entry.hook_size = 0;
            return Compare(entry) == std::string_view::npos;
        }
    }
    return false;
}

bool TakeSwapFailure() {
    return std::exchange(g_swap_failed, false);
}

OriginalCode::OriginalCode(std::span<const Entry> entries) {
    sites_.reserve(entries.size());  // 开始改以后不能再分配内存，失败了就没有人还原
    for (const Entry& entry : entries) {
        Site site{static_cast<unsigned char*>(const_cast<void*>(entry.address)), static_cast<std::size_t>(PatchSize(entry)), 0, {}};
        if (!IsPatched(site.code) || Compare(entry) != std::string_view::npos) {
            continue;
        }
        // 一直可写到换回来为止，这样换回来时不会失败。
        if (site.size > site.patched.size() || !VirtualProtect(site.code, site.size, PAGE_EXECUTE_READWRITE, &site.protect)) {
            Restore();
            g_swap_failed = true;
            throw std::runtime_error(kSwapFailed);
        }
        std::memcpy(site.patched.data(), site.code, site.size);
        sites_.push_back(site);
        for (std::size_t i = 0; i < site.size; ++i) {
            site.code[i] = static_cast<unsigned char>(Byte(&entry.signature[i * 3]));
        }
        FlushInstructionCache(GetCurrentProcess(), site.code, site.size);
    }
}

void OriginalCode::Restore() {
    for (; !sites_.empty(); sites_.pop_back()) {  // 倒着来：两处可能在同一页，最后要还原成最初的保护
        const Site& site = sites_.back();
        std::memcpy(site.code, site.patched.data(), site.size);
        FlushInstructionCache(GetCurrentProcess(), site.code, site.size);
        DWORD ignored;
        VirtualProtect(site.code, site.size, site.protect, &ignored);
    }
}

}  // namespace entries
