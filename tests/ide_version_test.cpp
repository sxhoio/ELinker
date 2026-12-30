// 核对各版本 e.exe 的地址换算表。
// 用法：ide_version_test <src 目录> [e.exe ...]
// 给了 e.exe 就拿文件里的内容逐处核对。它不能放进仓库，所以平时只查表本身，换算表改过以后要自己带上文件跑一遍。
#include "ide/ide_version.h"

#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <set>
#include <string>
#include <vector>

#include "check.h"
#include "ide/entries.h"

namespace {

using ide_version::Id;
constexpr std::uintptr_t kBase = 0x400000;

std::string ReadAll(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(file), {}};
}

// 源码里写死的每个主程序地址，表里都要有。注释里的不算。
void TestSourceAddresses(const std::filesystem::path& source) {
    std::set<std::uintptr_t> addresses;
    for (const auto& item : std::filesystem::recursive_directory_iterator(source)) {
        const auto name = item.path().filename().wstring();
        if (!item.is_regular_file() || name.starts_with(L"ide_version")) {
            continue;
        }
        const std::string text = ReadAll(item.path());
        for (std::size_t line = 0; line < text.size();) {
            const std::size_t end = std::min(text.find('\n', line), text.size());
            std::string code = text.substr(line, end - line);
            code.resize(std::min(code.find("//"), code.size()));
            line = end + 1;
            for (std::size_t at = 0; (at = code.find("0x", at)) != std::string::npos; at += 2) {
                std::size_t digits = 0;
                while (at + 2 + digits < code.size() && std::isxdigit(static_cast<unsigned char>(code[at + 2 + digits]))) {
                    ++digits;
                }
                if (digits == 6 && code[at + 2] >= '4' && code[at + 2] <= '6') {
                    addresses.insert(std::strtoul(code.c_str() + at, nullptr, 16));
                }
            }
        }
    }
    addresses.erase(kBase);
    CHECK(addresses.size() > 150);  // 太少就是没找对目录
    for (const std::uintptr_t address : addresses) {
        if (!ide_version::Find(address)) {
            std::printf("表里没有 0x%zX\n", static_cast<std::size_t>(address));
            CHECK(!"address missing from ide_version.cpp");
        }
    }
}

void TestTable() {
    CHECK(ide_version::Current() == Id::k595);  // 测试程序不是 IDE，一切照旧
    CHECK(ide_version::Moved(0x4CCCB0) == 0x4CCCB0 && ide_version::Moved(0x123456) == 0x123456);
    CHECK(!ide_version::Find(0x123456));

    CHECK(ide_version::ProjectField(Id::k595, 0x2B8) == 0x2B8);
    CHECK(ide_version::ProjectField(Id::k593, 0x2B8) == 0x2B8);
    CHECK(ide_version::ProjectField(Id::k593Patched, 0x2B8) == 0x28C);
    CHECK(ide_version::ProjectField(Id::k593Patched, 0x1B8) == 0x18C);
    CHECK(ide_version::ProjectField(Id::k593Patched, 0xF8) == 0xF8);

    const std::vector<unsigned char> empty(0x349000);
    CHECK(ide_version::Detect(empty.data(), empty.size()) == Id::k595);
    CHECK(ide_version::Detect(empty.data(), 0x1000) == Id::k595);
}

// 照 Windows 的做法把文件摊开，从 0x400000 开始。
std::vector<unsigned char> Map(const std::string& file) {
    const auto* const dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(file.data());
    if (file.size() < sizeof(*dos) || dos->e_magic != IMAGE_DOS_SIGNATURE) {
        return {};
    }
    const auto* const nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(file.data() + dos->e_lfanew);
    std::vector<unsigned char> image(nt->OptionalHeader.SizeOfImage);
    const IMAGE_SECTION_HEADER* section = IMAGE_FIRST_SECTION(nt);
    for (int i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++section) {
        std::memcpy(image.data() + section->VirtualAddress, file.data() + section->PointerToRawData,
                    std::min(section->SizeOfRawData, nt->OptionalHeader.SizeOfImage - section->VirtualAddress));
    }
    return image;
}

bool Same(const std::vector<unsigned char>& image, std::uintptr_t address, std::string_view signature) {
    for (std::size_t i = 0; i * 3 < signature.size(); ++i) {
        const std::size_t at = address - kBase + i;
        if (signature[i * 3] != '?' &&
            (at >= image.size() || image[at] != std::strtoul(std::string(signature.substr(i * 3, 2)).c_str(), nullptr, 16))) {
            return false;
        }
    }
    return true;
}

void TestFile(const std::filesystem::path& path) {
    const std::vector<unsigned char> image = Map(ReadAll(path));
    CHECK(!image.empty());
    const Id id = ide_version::Detect(image.data(), image.size());
    std::printf("%ls：认成 %d\n", path.c_str(), static_cast<int>(id));
    CHECK(id != Id::k595);
    for (const entries::Entry& entry : entries::Table()) {
        const auto* const row = ide_version::Find(reinterpret_cast<std::uintptr_t>(entry.address));
        CHECK_QUIET(row);
        if (row && !Same(image, row->to(id), row->code(id).empty() ? entry.signature : row->code(id))) {
            std::printf("不符：%s 0x%zX\n", entry.name, static_cast<std::size_t>(row->to(id)));
            CHECK(!"entry differs");
        }
    }
    for (const auto& row : ide_version::Rows()) {
        CHECK_QUIET(Same(image, row.to(id), row.code(id)));  // 包括只在别的文件里核对的那些
    }
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    TestTable();
    CHECK(argc > 1);
    if (argc > 1) {
        TestSourceAddresses(argv[1]);
    }
    for (int i = 2; i < argc; ++i) {
        TestFile(argv[i]);
    }
    return Failures();
}
