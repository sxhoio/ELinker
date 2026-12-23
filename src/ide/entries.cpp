#include "ide/entries.h"

#include <windows.h>

#include <cstdio>
#include <string_view>

namespace entries {
namespace {

struct Entry {
    const char* name;
    const void* address;
    std::string_view signature;  // 空格分隔的十六进制字节，?? 不比较
};

template <class Function>
const void* Address(Function function) {
    return reinterpret_cast<const void*>(function);
}

const Entry kEntries[] = {
    {"取行数", Address(GetRowCount), "83 EC 10 51 8D 4C 24 04 E8 ?? ?? ?? ?? 8D 4C 24 00"},
    {"行转文本", Address(FormatRows),
     "55 8B EC 6A FF 68 ?? ?? ?? ?? 64 A1 00 00 00 00 50 64 89 25 00 00 00 00 83 EC 24 53 8B 5D 0C"},
    {"构造缓冲区", Address(InitBuffer), "8B C1 33 C9 C7 00 ?? ?? ?? ?? C7 40 04"},
    {"释放缓冲区", Address(FreeBuffer), "56 8B F1 8B 46 08 50 E8 ?? ?? ?? ?? 33 C0 89 46 08"},
    {"内存导出", Address(SerializeProject),
     "6A FF 68 ?? ?? ?? ?? 64 A1 00 00 00 00 50 64 89 25 00 00 00 00 83 EC 78 56"},
    {"存成文件", Address(SaveProject),
     "55 8B EC 6A FF 68 ?? ?? ?? ?? 64 A1 00 00 00 00 50 64 89 25 00 00 00 00 81 EC A8 00 00 00 53 56 8B D9"},
    {"清空错误列表", Address(ClearErrors), "56 6A FF 8B F1 6A 00 E8 ?? ?? ?? ?? 8D 4E 14 E8 ?? ?? ?? ?? 5E C3"},
    {"追加缓冲区", Address(AppendBuffer), "56 57 8B 7C 24 10 85 FF 7E 3D 8B 71 10 8D 04 3E 50 E8 ?? ?? ?? ?? 85 C0"},
    {"构造文本包", Address(InitPackage),
     "55 8B EC 6A FF 68 ?? ?? ?? ?? 64 A1 00 00 00 00 50 64 89 25 00 00 00 00 51 89 4D F0 8B 4D F0 E8 ?? ?? ?? ?? "
     "8B 4D F0"},
    {"析构文本包", Address(FreePackage),
     "6A FF 68 ?? ?? ?? ?? 64 A1 00 00 00 00 50 64 89 25 00 00 00 00 83 EC 08 53 56 8B F1 57 89 74 24 0C C7 44 24 "
     "1C 21 00 00 00"},
    {"解析文本", Address(ParseText),
     "8B 44 24 04 C7 05 ?? ?? ?? ?? 01 00 00 00 50 E8 ?? ?? ?? ?? C7 05 ?? ?? ?? ?? 00 00 00 00"},
    {"追加记录", Address(AppendRecords), "83 EC 08 53 55 8B 6C 24 1C 56 85 ED 8B D9 0F 84 ?? ?? ?? ?? 8B 74 24 18"},
    {"析构子程序", Address(DestroySub),
     "55 8B EC 6A FF 68 ?? ?? ?? ?? 64 A1 00 00 00 00 50 64 89 25 00 00 00 00 51 89 4D F0 C7 45 FC 09 00 00 00"},
    {"释放对象", Address(Delete), "FF 74 24 04 E8 ?? ?? ?? ?? 59 C3"},
    {"移出数组", Address(RemoveFromArray), "8B 54 24 04 56 8B F1 57 8B 7C 24 10 8B 46 08 2B C2 2B C7 74 1A 8B 4E 04"},
    {"选择行", Address(SelectRows),
     "83 EC 0C 8B 44 24 10 53 56 57 8B F9 50 89 7C 24 10 E8 ?? ?? ?? ?? 8B 4C 24 20"},
    {"替换选区", Address(ReplaceSelection),
     "6A FF 68 ?? ?? ?? ?? 64 A1 00 00 00 00 50 64 89 25 00 00 00 00 81 EC 4C 01 00 00 53 8B D9"},
    {"清除选区", Address(ClearSelection),
     "64 A1 00 00 00 00 6A FF 68 ?? ?? ?? ?? 50 8B 44 24 14 64 89 25 00 00 00 00 83 EC 28"},
    {"校正光标", Address(FixCaret), "53 8B 5C 24 08 56 8B F1 57 8B 7E 74 85 FF 7C 09 E8 ?? ?? ?? ?? 3B F8 7C 11"},
    {"移动光标", Address(MoveCaret),
     "6A FF 68 ?? ?? ?? ?? 64 A1 00 00 00 00 50 64 89 25 00 00 00 00 81 EC 90 00 00 00 8B 84 24 A0 00 00 00"},
    {"取滚动位置", Address(GetScroll), "56 8B F1 57 8B 7C 24 0C 8B 46 6C 57 83 F8 01 75 17 E8 ?? ?? ?? ?? 85 C0"},
    {"滚动到行", Address(ScrollToRow), "83 EC 10 53 8B 5C 24 18 56 57 8B F1 53 E8 ?? ?? ?? ?? 8B F8 85 FF 75 0E"},
    {"创建页", Address(CreatePage),
     "64 A1 00 00 00 00 6A FF 68 ?? ?? ?? ?? 50 64 89 25 00 00 00 00 53 8B D9 55 56 57 8B 8B 50 09 00 00 8B 01 FF "
     "50 6C"},
    {"设置页标题", Address(SetPageTitle),
     "6A FF 68 ?? ?? ?? ?? 64 A1 00 00 00 00 50 64 89 25 00 00 00 00 51 A1 ?? ?? ?? ?? 56 89 44 24 04 8B 74 24 18"},
    {"插入空数据类型", Address(InsertDataType), "51 56 6A 00 6A 00 8D 44 24 0C 6A 00 8B F1 50 6A 00 8B 4E 74 6A 00 6A 00"},
    {"插入空 DLL 命令", Address(InsertDllCommand), "51 56 6A 00 6A 00 8D 44 24 0C 6A 00 8B F1 50 6A 00 8B 4E 74 6A 00 6A 00"},
    {"屏蔽语句", Address(MaskStatements),
     "6A FF 68 ?? ?? ?? ?? 64 A1 00 00 00 00 50 64 89 25 00 00 00 00 83 EC 44"},
    {"检查语句", Address(CheckStatement),
     "64 A1 00 00 00 00 6A FF 68 ?? ?? ?? ?? 50 64 89 25 00 00 00 00 83 EC 14 8D 44 24 04 8D 54 24 0C 53 55 56 8B 5C "
     "24 30"},
    {"取语句长度", Address(GetStatementSize),
     "56 8B 74 24 08 8A 06 50 E8 ?? ?? ?? ?? 83 C4 04 85 C0 75 07 B8 01 00 00 00 5E C3 57 8D 7E 01"},
    {"替换语句", Address(ReplaceStatement),
     "6A FF 68 ?? ?? ?? ?? 64 A1 00 00 00 00 50 64 89 25 00 00 00 00 81 EC BC 03 00 00 8B 8C 24 D8 03 00 00 53"},
    {"重建索引", Address(RebuildIndexes), "6A FF 68 58 11 5F 00 64 A1 00 00 00 00 50 64 89"},
    {"构造字符串", Address(InitString), "A1 ?? ?? ?? ?? 53 8B 5C 24 08 56 8B F1 57 85 DB 89 06"},
    {"复制字符串", Address(CopyString), "56 8B F1 8B 4C 24 08 8B 01 83 78 F4 00 7C 0E 89 06"},
    {"析构字符串", Address(FreeString), "56 8B F1 8B 06 8D 48 F4 3B 0D ?? ?? ?? ?? 74 18 83 C0 F4"},
    {"字符串赋值", Address(AssignString), "56 57 8B 7C 24 0C 8B F1 8B 0E 8B 07 3B C8 74 39 83 79 F4 00"},
    {"改对象名称", Address(SetObjectName),
     "6A FF 68 ?? ?? ?? ?? 64 A1 00 00 00 00 50 64 89 25 00 00 00 00 51 A1 ?? ?? ?? ?? 53 55 56 57 89 44 24 10 8B 6C 24 "
     "24 8B 5C 24 2C"},
    {"改变量名称", Address(SetVarName),
     "64 A1 00 00 00 00 6A FF 68 ?? ?? ?? ?? 50 64 89 25 00 00 00 00 53 56 8B 74 24 1C 57 8B 7C 24 28 6A 00 6A 00 57 8B "
     "CE E8 ?? ?? ?? ?? 85 C0 0F 84 ?? ?? ?? ?? 8B 16 50 8B CE FF 52 14"},
    {"改失效编号的名称", Address(SetLostName),
     "51 8B 44 24 08 53 55 89 4C 24 08 8B 49 0C 56 57 50 81 C1 F4 02 00 00"},
    {"改记录名称", Address(SetRecordName),
     "8B 44 24 04 53 57 6A 00 6A 00 8B F9 50 E8 ?? ?? ?? ?? 8B D8 85 DB 74 36 8B 17 55 56 53 8B CF FF 52 14"},
    {"改对照表里的名称", Address(SetLostNameQuietly), "8B 44 24 08 83 EC 14 85 C0 53 55 56 57 8B F9 0F 84"},
    {"检查名称", Address(IsValidName), "8B 44 24 08 53 8B 5C 24 08 55 56 57 85 C0 74 02 89 18"},
    {"检查语句文字", Address(CheckText),
     "64 A1 00 00 00 00 6A FF 68 ?? ?? ?? ?? 50 64 89 25 00 00 00 00 53 56 57 8B 7C 24 30"},
    {"取语句文字", Address(GetStatementText), "53 8B 5C 24 0C 56 8B F1 57 8B CB E8 ?? ?? ?? ?? 8B 86 CC 00 00 00"},
    {"查找数据类型", Address(FindType),
     "83 EC 0C 53 8B 5C 24 14 55 56 57 8B E9 53 89 6C 24 1C E8 ?? ?? ?? ?? 83 C4 04 83 F8 01 0F 84"},
    {"设置变量类型", Address(SetVarType), "83 EC 14 8B 44 24 24 8B 4C 24 1C 6A 00 6A 00 50 E8 ?? ?? ?? ?? 85 C0 89 44 24 00 0F 84"},
    {"设置返回类型", Address(SetReturnType), "8B 44 24 04 83 EC 18 83 F8 34 74 41 3D AF 02 00 00"},
    {"刷新打开的页", Address(RefreshEditors), "83 EC 08 8B 81 58 04 00 00 53 48 57 8B 7C 24 14 89 4C 24 08"},
    {"刷新属性表", Address(RefreshPropertyPane),
     "64 A1 00 00 00 00 6A FF 68 ?? ?? ?? ?? 50 64 89 25 00 00 00 00 83 EC 0C 53 55 56 8B 74 24 28 8B D9"},
    {"刷新程序树", Address(MarkTreeChanged), "8B 89 4C 09 00 00 E9"},
    {"开始撤销事务", Address(BeginUndo),
     "53 55 56 8B F1 57 8D 7E 20 8B CF E8 ?? ?? ?? ?? 6A 01 8B CF C7 46 34 00 00 00 00"},
    {"提交撤销事务", Address(CommitUndo),
     "53 55 56 8B F1 57 8B 46 04 83 F8 FF 0F 84 ?? ?? ?? ?? 3B 46 30 75 0E 8B CE"},
    {"撤销一步", Address(StepUndo),
     "64 A1 00 00 00 00 6A FF 68 ?? ?? ?? ?? 50 64 89 25 00 00 00 00 81 EC E0 00 00 00 53 55 56 8B B4 24 FC"},
};

int HexDigit(char digit) {
    return digit <= '9' ? digit - '0' : digit - 'A' + 10;
}

}  // namespace

std::string Mismatch() {
    if (GetModuleHandleW(nullptr) != reinterpret_cast<HMODULE>(0x400000)) {
        return "主程序没有装在 0x400000";
    }
    for (const Entry& entry : kEntries) {
        const auto* code = static_cast<const unsigned char*>(entry.address);
        for (std::size_t i = 0; i * 3 < entry.signature.size(); ++i) {
            const char* hex = &entry.signature[i * 3];
            if (hex[0] == '?') {
                continue;
            }
            const int expected = HexDigit(hex[0]) * 16 + HexDigit(hex[1]);
            if (code[i] != expected) {
                char message[200];
                std::snprintf(message, sizeof(message),
                              "入口“%s”（0x%p）偏移 %zu 处应为 %02X，实际是 %02X，可能被其他插件改过", entry.name,
                              entry.address, i, expected, code[i]);
                return message;
            }
        }
    }
    return {};
}

}  // namespace entries
