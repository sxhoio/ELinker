// export_project 不碰 IDE 的部分：文件名、清单、增删改、拒绝覆盖、写失败，以及几种文本的写法。
#include <windows.h>

#include <algorithm>
#include <fstream>
#include <iterator>

#include <nlohmann/json.hpp>

#include "check.h"
#include "export_files.h"
#include "export_tool.h"

namespace fs = std::filesystem;
using export_files::File;
using export_files::Names;
using export_files::Project;
using export_files::Summary;

namespace {

const Project kProject{"aaaa", "s1"};

std::string Read(const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(file), {}};
}

void Put(const fs::path& path, const std::string& text) {
    fs::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary) << text;
}

File Text(const std::string& path, const std::string& text) {
    return {path, {}, text, {}, false};
}

Summary Export(const fs::path& folder, const std::vector<File>& files, const Project& project = kProject,
               const std::set<std::string>& keep = {}) {
    Summary summary;
    export_files::Write(folder, project, files, keep, [] {}, summary);
    return summary;
}

// 返回拒绝的原因，没有拒绝时为空。
std::string Refusal(const fs::path& folder, const std::vector<File>& files, const Project& project = kProject) {
    try {
        Export(folder, files, project);
    } catch (const export_files::Problem& problem) {
        return problem.what();
    }
    return {};
}

void TestNames() {
    Names names;
    CHECK(names.Add("代码", "程序集1", ".txt") == "代码/程序集1.txt");
    CHECK(names.Add("代码", "Abc", ".txt") == "代码/Abc.txt");
    CHECK(names.Add("代码", "abc", ".txt") == "代码/abc~2.txt");
    for (const char* bad : {"CON", "nul.x", "com1", "a<b>:c\"d/e\\f|g?h*i", "尾点.", "尾空格 ", "", "..", "."}) {
        const std::string path = names.Add("代码", bad, ".txt");
        const std::string file = path.substr(path.find('/') + 1);
        const bool safe = file.find_first_of("<>:\"/\\|?*") == std::string::npos && file != ".txt" &&
                          path != std::string("代码/") + bad + ".txt";
        if (!safe) std::printf("     %s -> %s\n", bad, path.c_str());
        CHECK(safe);
    }
    CHECK(names.Add("", "a?", ".txt") != names.Add("", "a*", ".txt"));
    CHECK(Names().Add("", "a?", ".txt") == Names().Add("", "a?", ".txt"));  // 稳定
    CHECK(Names().Add("代码", std::string(400, 'x'), ".txt").size() < 130);
}

void TestSync(const fs::path& root) {
    const fs::path folder = root / L"导出";
    std::vector<File> files = {Text("代码/甲.txt", "1\n"), Text("代码/乙.txt", "2\n"), Text("常量.txt", "c\n")};
    Summary summary = Export(folder, files);
    CHECK(summary.added == 3 && !summary.updated && !summary.removed && !summary.unchanged);
    CHECK(Read(folder / L"代码" / L"甲.txt") == "1\n");

    const auto written = fs::last_write_time(folder / L"代码" / L"甲.txt");
    summary = Export(folder, files);
    CHECK(summary.unchanged == 3 && !summary.added && !summary.updated);
    CHECK(fs::last_write_time(folder / L"代码" / L"甲.txt") == written);

    Put(folder / L"README.md", "mine");
    Put(folder / L".git" / L"config", "git");
    Put(folder / L"代码" / L"我的.txt", "mine");
    files = {Text("代码/甲.txt", "changed\n"), Text("代码/丙.txt", "2\n")};
    summary = Export(folder, files);
    CHECK(summary.updated == 1 && summary.added == 1 && summary.removed == 2);
    CHECK(!fs::exists(folder / L"代码" / L"乙.txt") && !fs::exists(folder / L"常量.txt"));
    CHECK(Read(folder / L"README.md") == "mine" && Read(folder / L".git" / L"config") == "git" &&
          Read(folder / L"代码" / L"我的.txt") == "mine");

    // 要写的位置是用户的文件：什么都不写。
    CHECK(!Refusal(folder, {Text("代码/甲.txt", "new\n"), Text("代码/我的.txt", "x")}).empty());
    CHECK(Read(folder / L"代码" / L"甲.txt") == "changed\n" && Read(folder / L"代码" / L"我的.txt") == "mine");

    // 读不出来的和它所在目录里的旧文件都保留。
    File unreadable = Text("代码/甲.txt", "");
    unreadable.unreadable = true;
    summary = Export(folder, {unreadable}, kProject, {"代码"});
    CHECK(!summary.removed && Read(folder / L"代码" / L"甲.txt") == "changed\n" && fs::exists(folder / L"代码" / L"丙.txt"));
    File failing = Text("代码/甲.txt", "");
    failing.load = []() -> std::string { throw export_files::Unreadable("坏了"); };
    summary = Export(folder, {failing});
    CHECK(summary.failed.size() == 1 && !summary.removed && fs::exists(folder / L"代码" / L"丙.txt"));

    // 只改大小写。
    Export(folder, {Text("代码/Ab.txt", "1")});
    Export(folder, {Text("代码/AB.txt", "1")});
    bool renamed = false;
    for (const auto& entry : fs::directory_iterator(folder / L"代码")) renamed |= entry.path().filename() == L"AB.txt";
    CHECK(renamed);

    // 别的工程。没保存过的只认同一次打开。
    CHECK(!Refusal(folder, files, {"bbbb", "s2"}).empty());
    CHECK(!Refusal(folder, files, {"", "s2"}).empty());
    const fs::path unsaved = root / L"未保存";
    Export(unsaved, files, {"", "s1"});
    CHECK(Refusal(unsaved, files, {"", "s2"}).size() && Refusal(unsaved, files, {"", "s1"}).empty());
    CHECK(Refusal(unsaved, files, {"cccc", "s1"}).empty());  // 这次打开里保存过了
}

void TestRefusals(const fs::path& root) {
    const std::vector<File> files = {Text("代码/甲.txt", "1")};
    const fs::path full = root / L"非空";
    Put(full / L"别的.txt", "x");
    CHECK(!Refusal(full, files).empty());
    CHECK(!fs::exists(full / L"代码") && !fs::exists(full / export_files::kManifest));
    CHECK(!Refusal(full / L"别的.txt", files).empty());
    CHECK(!Refusal(L"相对路径", files).empty());

    // 恶意清单。
    const fs::path victim = root / L"victim.txt";
    Put(victim, "keep");
    const fs::path folder = root / L"恶意";
    Export(folder, files);
    const std::string good = Read(folder / export_files::kManifest);
    Put(folder / L".git" / L"config", "git");
    for (const std::string& bad : {std::string("../victim.txt"), std::string("代码/../../victim.txt"),
                                   std::string("代码\\..\\..\\victim.txt"), victim.generic_string(), std::string("/victim.txt"),
                                   std::string(".git/config"), std::string("README.md"), std::string("代码/a:b"),
                                   std::string("代码/x/y.txt")}) {
        nlohmann::json manifest = nlohmann::json::parse(good);
        manifest["files"].push_back({{"path", bad}});
        Put(folder / export_files::kManifest, manifest.dump());
        const bool refused = !Refusal(folder, {}).empty();
        if (!refused) std::printf("     %s\n", bad.c_str());
        CHECK(refused && Read(victim) == "keep" && Read(folder / L".git" / L"config") == "git");
    }
    Put(folder / export_files::kManifest, "{}");
    CHECK(!Refusal(folder, files).empty());

    // 指到文件夹外的链接。
    Put(folder / export_files::kManifest, good);
    fs::remove_all(folder / L"代码");
    const fs::path outside = root / L"外面";
    Put(outside / L"甲.txt", "outside");
    const std::wstring command = L"cmd /c mklink /J \"" + (folder / L"代码").wstring() + L"\" \"" + outside.wstring() + L"\" >nul";
    CHECK(_wsystem(command.c_str()) == 0);
    CHECK(!Refusal(folder, files).empty() && !Refusal(folder, {}).empty());
    CHECK(Read(outside / L"甲.txt") == "outside");
    RemoveDirectoryW((folder / L"代码").c_str());
}

void TestWriteFailure(const fs::path& root) {
    const fs::path folder = root / L"失败";
    std::vector<File> files = {Text("代码/甲.txt", "1"), Text("代码/乙.txt", "2")};
    Export(folder, files);
    files = {Text("代码/甲.txt", "11"), Text("代码/乙.txt", "22"), Text("代码/丙.txt", "33")};
    SetFileAttributesW((folder / L"代码" / L"乙.txt").c_str(), FILE_ATTRIBUTE_READONLY);
    Summary summary;
    std::string problem;
    try {
        export_files::Write(folder, kProject, files, {}, [] {}, summary);
    } catch (const export_files::Problem& error) {
        problem = error.what();
    }
    CHECK(problem.find("代码/乙.txt") != std::string::npos && summary.updated == 1);
    CHECK(!fs::exists(folder / L"代码" / L"乙.txt.elinker-tmp"));
    SetFileAttributesW((folder / L"代码" / L"乙.txt").c_str(), FILE_ATTRIBUTE_NORMAL);
    summary = Export(folder, files);  // 下次接着做
    CHECK(summary.unchanged == 1 && summary.updated == 1 && summary.added == 1);

    // 中途中止后，已经写出的文件仍然记在清单里。
    File abort = Text("代码/丁.txt", "");
    abort.load = []() -> std::string { throw std::runtime_error("abort"); };
    try {
        Export(folder, {Text("代码/戊.txt", "5"), abort});
    } catch (const std::runtime_error&) {
    }
    summary = Export(folder, {});
    CHECK(summary.removed == 4 && !fs::exists(folder / L"代码"));
}

// 路径太长、末尾带空格或点时说清原因，什么都不建。
void TestBadFolder(const fs::path& root) {
    const std::vector<File> files = {Text("代码/甲.txt", "1")};
    const auto of_length = [&](std::size_t length) {
        std::wstring path = root.native() + L"\\长";
        while (path.size() + 41 < length) path += L"\\" + std::wstring(40, L'长');
        path += L"\\" + std::wstring(length - path.size() - 1, L'长');
        return fs::path(path);
    };
    CHECK(Export(of_length(247), files).added == 1);
    CHECK(Export(of_length(247), files).unchanged == 1);
    CHECK(Refusal(of_length(248), files).find("太长") != std::string::npos);
    for (const wchar_t* name : {L"尾空格 ", L"尾点.", L"中间 \\子"}) {
        CHECK(Refusal(root / name, files).find("末尾有空格或点") != std::string::npos);
    }
    CHECK(!fs::exists(root / L"尾空格") && !fs::exists(root / L"尾点") && !fs::exists(root / L"中间"));
}

// 没写出来的资源，清单里注明；一直写不出时再次导出不算变化。
void TestMissing(const fs::path& root) {
    const fs::path folder = root / L"缺";
    File blocked = Text("图片/甲.bin", "");
    blocked.load = []() -> std::string { throw export_files::Unreadable("拦下了"); };
    Summary summary;
    File list = Text("图片/清单.txt", "");
    list.load = [&summary] {
        export_text::Resource resource{"甲.bin", "甲", "unknown", 1, false, {}};
        resource.missing = !summary.failed.empty();
        return export_text::Resources({resource});
    };
    export_files::Write(folder, kProject, {blocked, list}, {}, [] {}, summary);
    CHECK(Read(folder / L"图片" / L"清单.txt").find("状态: 没有写出\n") != std::string::npos && summary.added == 1);
    summary = {};
    export_files::Write(folder, kProject, {blocked, list}, {}, [] {}, summary);
    CHECK(summary.unchanged == 1 && summary.updated == 0);
}

void TestText() {
    const std::string text = export_text::Constants(
        {{"甲", records::Type::kLongText, "a\"b\n[常量] 假的\n", {}, true, "备注", ""},
         {"乙", records::Type::kNumber, "3.5", {}, false, "", ""}});
    CHECK(text.find("    |a\"b\n    |[常量] 假的\n    |\n") != std::string::npos);
    CHECK(text.find("值: 3.5\n") != std::string::npos);
    CHECK(export_text::Constants({}).empty());

    commands::ModuleContents contents;
    contents.classes = {"空类"};
    commands::Command method;
    method.kind = commands::Command::Kind::kModuleMethod;
    method.name = "类甲.取值";
    method.return_type = "整数型";
    method.arguments = {{"下标", "整数型", "从 1 起", "", true, false, false}};
    commands::Command dll;
    dll.kind = commands::Command::Kind::kDllCommand;
    dll.name = "睡眠";
    dll.library_file = "kernel32.dll";
    dll.entry = "Sleep";
    contents.items = {method, dll};
    const std::string module = export_text::Module("示例", contents);
    CHECK(module.find(".程序集 类甲, , 公开\n\n.子程序 取值, 整数型, 公开\n    .参数 下标, 整数型, 可空, 从 1 起\n") !=
          std::string::npos);
    CHECK(module.find(".程序集 空类") != std::string::npos);
    CHECK(module.find(".DLL命令 睡眠, , \"kernel32.dll\", \"Sleep\", 公开\n") != std::string::npos);
    CHECK(export_text::Module("空", {}).empty());
}

}  // namespace

int main() {
    SetConsoleOutputCP(CP_UTF8);
    const TestData data;
    TestNames();
    TestSync(data.path);
    TestRefusals(data.path);
    TestWriteFailure(data.path);
    TestBadFolder(data.path);
    TestMissing(data.path);
    TestText();
    return Failures();
}
