// save_project 的开关、参数和结果。不需要 IDE。
#include <windows.h>

#include "app_data.h"
#include "arguments.h"
#include "check.h"
#include "ide/project_save.h"
#include "save_tool.h"

using nlohmann::json;

namespace {

std::string Refusal(const Tool& tool) {
    try {
        tool.call(0, json::object());
    } catch (const ToolError& error) {
        return error.what();
    }
    return {};
}

void TestTool() {
    MainThread main_thread(nullptr, std::chrono::milliseconds(100));
    const Tool tool = MakeSaveTool(main_thread, std::make_shared<Workspace>(main_thread, nullptr, L"unused"));
    CHECK(tool.name == "save_project" && !tool.read_only);
    CHECK(CheckArguments(tool.input_schema, json::object()).empty());
    CHECK(CheckArguments(tool.input_schema, {{"expected_project_path", "C:/a.e"}}).empty());
    CHECK(!CheckArguments(tool.input_schema, {{"path", "C:/a.e"}}).empty());
    for (const char* part : {"用户明确要求保存", "允许 AI 保存工程", "had_changes", "另存为"}) {
        CHECK(tool.description.find(part) != std::string::npos);
    }
    // 没勾选时在做任何别的事以前就拒绝；每次调用都重新读设置。
    const char kNotAllowed[] = "没有允许 AI 保存工程";
    EditConfig([](Config& config) { config.allow_save = false; });
    CHECK(Refusal(tool).find(kNotAllowed) != std::string::npos);
    EditConfig([](Config& config) { config.allow_save = true; });
    const std::string other = Refusal(tool);  // 测试程序不是易语言
    CHECK(!other.empty() && other.find(kNotAllowed) == std::string::npos);
    EditConfig([](Config& config) { config.allow_save = false; });
    CHECK(Refusal(tool).find(kNotAllowed) != std::string::npos);
}

void TestResult() {
    Workspace::SaveResult saved{"C:\\a.e", 5'000'000'000ull, "2026-12-24T03:10:22+08:00", true, "", ""};
    json result = SaveJson(saved);
    CHECK((result == json{{"saved", true}, {"size", 5'000'000'000ull}, {"mtime", saved.mtime}, {"had_changes", true}, {"backup", nullptr}}));
    saved.backup = R"(C:\备份\1.e)";
    saved.note = "提醒";
    result = SaveJson(saved);
    CHECK(result["backup"] == saved.backup && result["note"] == "提醒");
}

std::string Section(std::uint32_t type, const std::string& data) {
    std::string head(8 + 0x5C, '\0');
    const auto put = [&](std::size_t at, std::uint32_t value) { std::memcpy(head.data() + at, &value, 4); };
    put(0, 0x15117319);
    put(8, type);
    put(8 + 0x30, static_cast<std::uint32_t>(data.size()));
    return head + data;
}

// 写了一半的文件要认得出来，否则会误报成功。
void TestWholeFile(const std::filesystem::path& folder) {
    const std::filesystem::path path = folder / L"工程.e";
    const auto whole = [&](const std::string& bytes, bool password = false) {
        CHECK(WriteFileBytes(path.wstring(), bytes));
        return project::IsWholeFile(path, password);
    };
    const std::string good = "CNWTEPRG" + Section(1, std::string(100'000, 'x')) + Section(2, "") + Section(0x07007319, "");
    CHECK(whole(good));
    for (const std::size_t size : {std::size_t{0}, std::size_t{7}, std::size_t{8}, std::size_t{50}, std::size_t{60'000}, good.size() - 101, good.size() - 1}) {
        CHECK(!whole(good.substr(0, size)));
    }
    CHECK(!whole(good + "x") && !whole("X" + good.substr(1)));
    const std::string mark("WTLE\1\0\0\0", 8);
    CHECK(whole(mark + std::string(100, 'z'), true) && !whole(mark + std::string(20, 'z'), true));
    CHECK(!whole(good, true) && !whole(mark + std::string(32, 'z') + good, true) && !whole(mark + std::string(100, 'z')));
    std::filesystem::remove(path);
    CHECK(!project::IsWholeFile(path, false) && !project::IsWholeFile(path, true));
}

}  // namespace

int main() {
    const TestData data;
    SetConsoleOutputCP(CP_UTF8);
    TestTool();
    TestResult();
    wchar_t folder[MAX_PATH];
    GetEnvironmentVariableW(L"LOCALAPPDATA", folder, MAX_PATH);
    TestWholeFile(folder);
    return Failures();
}
