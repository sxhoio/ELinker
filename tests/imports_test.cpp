// 检查 ELinker.fne 的导入表：Windows 7 SP1 没有的函数只要出现一个，那里就整个加载不了。
// 编译器和标准库升级时会悄悄带进新函数，所以每次构建都查。
// 用法：imports_test <ELinker.fne 的路径> <允许名单>
#include <windows.h>

#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace {

using Names = std::set<std::string>;  // “小写的 DLL 名!函数名”，按序号导入的函数名写成 #序号

struct Image {
    explicit Image(const char* path) {
        std::ifstream file(path, std::ios::binary);
        bytes.assign(std::istreambuf_iterator<char>(file), {});
        IMAGE_DOS_HEADER dos;
        if (!Read(0, dos) || dos.e_magic != IMAGE_DOS_SIGNATURE || !Read(static_cast<DWORD>(dos.e_lfanew), nt) ||
            nt.Signature != IMAGE_NT_SIGNATURE || nt.FileHeader.Machine != IMAGE_FILE_MACHINE_I386) {
            return;
        }
        DWORD at = static_cast<DWORD>(dos.e_lfanew) + offsetof(IMAGE_NT_HEADERS32, OptionalHeader) +
                   nt.FileHeader.SizeOfOptionalHeader;
        sections.resize(nt.FileHeader.NumberOfSections);
        valid = true;
        for (IMAGE_SECTION_HEADER& section : sections) {
            valid = valid && Read(at, section);
            at += sizeof(section);
        }
    }

    template <class T>
    bool Read(DWORD offset, T& value) const {
        if (offset > bytes.size() || bytes.size() - offset < sizeof(T)) {
            return false;
        }
        std::memcpy(&value, bytes.data() + offset, sizeof(T));
        return true;
    }

    // 载入后的相对地址对应文件里的哪个位置。不在任何一节里就返回一个肯定读不到的位置。
    DWORD Offset(DWORD rva) const {
        for (const IMAGE_SECTION_HEADER& section : sections) {
            if (rva >= section.VirtualAddress && rva - section.VirtualAddress < section.SizeOfRawData) {
                return rva - section.VirtualAddress + section.PointerToRawData;
            }
        }
        return MAXDWORD;
    }

    std::string Text(DWORD rva) const {
        std::string text;
        for (DWORD at = Offset(rva); at < bytes.size() && bytes[at] != '\0'; ++at) {
            text += bytes[at];
        }
        return text;
    }

    const IMAGE_DATA_DIRECTORY& Directory(int index) const { return nt.OptionalHeader.DataDirectory[index]; }

    std::vector<char> bytes;
    IMAGE_NT_HEADERS32 nt{};
    std::vector<IMAGE_SECTION_HEADER> sections;
    bool valid = false;
};

void AddFunctions(const Image& image, std::string dll, DWORD table, Names& names) {
    for (char& c : dll) {
        c = c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
    }
    IMAGE_THUNK_DATA32 thunk;
    for (DWORD at = image.Offset(table); image.Read(at, thunk) && thunk.u1.AddressOfData; at += sizeof(thunk)) {
        names.insert(dll + "!" +
                     (IMAGE_SNAP_BY_ORDINAL32(thunk.u1.Ordinal)
                          ? "#" + std::to_string(IMAGE_ORDINAL32(thunk.u1.Ordinal))
                          : image.Text(thunk.u1.AddressOfData + offsetof(IMAGE_IMPORT_BY_NAME, Name))));
    }
}

Names Imports(const Image& image) {
    Names names;
    IMAGE_IMPORT_DESCRIPTOR entry;
    for (DWORD at = image.Offset(image.Directory(IMAGE_DIRECTORY_ENTRY_IMPORT).VirtualAddress);
         image.Read(at, entry) && entry.Name; at += sizeof(entry)) {
        AddFunctions(image, image.Text(entry.Name),
                     entry.OriginalFirstThunk ? entry.OriginalFirstThunk : entry.FirstThunk, names);
    }
    // 延迟加载的函数不影响加载，但用到时同样会失败。
    IMAGE_DELAYLOAD_DESCRIPTOR delayed;
    if (const DWORD table = image.Directory(IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT).VirtualAddress) {
        for (DWORD at = image.Offset(table); image.Read(at, delayed) && delayed.DllNameRVA; at += sizeof(delayed)) {
            AddFunctions(image, image.Text(delayed.DllNameRVA), delayed.ImportNameTableRVA, names);
        }
    }
    return names;
}

// 名单的格式见它的开头。
Names ReadAllowed(const char* path) {
    Names names;
    std::ifstream file(path);
    std::string dll;
    for (std::string line; std::getline(file, line);) {
        std::istringstream words(line.substr(0, line.find(';')));
        for (std::string word; words >> word;) {
            if (word.front() == '[') {
                dll = word.substr(1, word.size() - 2);
            } else {
                names.insert(dll + "!" + word);
            }
        }
    }
    return names;
}

std::vector<std::string> NotAllowed(const Names& imports, const Names& allowed) {
    std::vector<std::string> found;
    for (const std::string& name : imports) {
        if (!allowed.contains(name)) {
            found.push_back(name);
        }
    }
    return found;
}

int g_failures = 0;

void Report(const char* what, bool ok) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    g_failures += ok ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc != 3) {
        std::puts("用法：imports_test <ELinker.fne 的路径> <允许名单>");
        return 2;
    }
    const Names allowed = ReadAllowed(argv[2]);
    const Image plugin(argv[1]);
    const Names imports = Imports(plugin);
    Report("read the import table and the list", plugin.valid && imports.size() > 100 && allowed.size() > 100);

    const auto found = NotAllowed(imports, allowed);
    for (const std::string& name : found) {
        std::printf("     不在允许名单里：%s\n", name.c_str());
    }
    if (!found.empty()) {
        std::puts("     先在微软文档里查它最低要什么系统。Windows 7 SP1 就有的，加进 tests/allowed_imports.txt；没有的不能直接用，\n"
                  "     标准库带进来的可以照 src/old_windows.cpp 的办法顶替。");
    }
    Report("only functions that Windows 7 SP1 has", found.empty());

    const IMAGE_OPTIONAL_HEADER32& header = plugin.nt.OptionalHeader;
    const auto up_to_windows_7 = [](WORD major, WORD minor) { return major < 6 || (major == 6 && minor <= 1); };
    Report("required system version is not newer than Windows 7",
           up_to_windows_7(header.MajorSubsystemVersion, header.MinorSubsystemVersion) &&
               up_to_windows_7(header.MajorOperatingSystemVersion, header.MinorOperatingSystemVersion));

    // 确认这个检查真的查得出来：本程序故意用了一个 Windows 8 才有的函数。
    FILETIME now;
    GetSystemTimePreciseAsFileTime(&now);
    char self[MAX_PATH];
    GetModuleFileNameA(nullptr, self, MAX_PATH);
    bool caught = false;
    for (const std::string& name : NotAllowed(Imports(Image(self)), allowed)) {
        caught = caught || name == "kernel32.dll!GetSystemTimePreciseAsFileTime";
    }
    Report("finds a function that Windows 7 does not have", caught && now.dwHighDateTime != 0);

    std::printf("%d failure(s)\n", g_failures);
    return g_failures == 0 ? 0 : 1;
}
