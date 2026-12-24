// 备份文件夹里的文件和出严重错误以后找回改动：起名、占住、清理、哪些代码页写成文件、说明.txt、给用户的话。不需要 IDE。
#include <windows.h>

#include <algorithm>
#include <cstring>
#include <functional>
#include <iterator>
#include <map>
#include <random>
#include <set>

#include "app_data.h"
#include "check.h"
#include "ide/project.h"
#include "ide/recovery.h"
#include "text.h"

namespace fs = std::filesystem;
using recovery::Kind;
using recovery::Page;
using recovery::When;

namespace {

bool Has(const std::string& text, std::string_view part) {
    return text.find(part) != std::string::npos;
}

std::string Read(const fs::path& path) {
    return ReadFileBytes(path.wstring(), 1 << 20);
}

std::size_t FilesIn(const fs::path& folder) {
    std::error_code ignored;
    const fs::directory_iterator files(folder, ignored);
    return static_cast<std::size_t>(std::distance(begin(files), end(files)));
}

bool Write(const fs::path& path, std::string_view text = "x") {
    return WriteFileBytes(path.wstring(), text);
}

// 文件夹里名称带有这一段的个数。
int Count(const fs::path& folder, const std::wstring& part) {
    return static_cast<int>(std::ranges::count_if(fs::directory_iterator(folder), [&](const auto& entry) {
        return entry.path().filename().wstring().find(part) != std::wstring::npos;
    }));
}

Page Code(std::uint64_t key, const std::string& name, const std::string& text = {}, const std::string& note = {}) {
    return {key, name, note, true, text};
}

Page Window(std::uint64_t key, const std::string& name) {
    return {key, name, {}, false, {}};
}

struct Options {
    Kind kind = Kind::kFirst;
    std::uint32_t project = 1;
    bool encrypted = false;
    int cost = 100000;  // 默认总是没到换副本的时间
    std::wstring name = L"甲 乙";
    project::SaveMark saving;
};

// 写一份副本并从它开始，返回它的路径。
fs::path Begin(const fs::path& folder, const Options& options, const std::vector<Page>& pages) {
    recovery::Draft draft(folder);
    CHECK_QUIET(draft.Write("工程", "结尾"));
    recovery::Backup backup = draft.Commit(options.kind, options.name);
    const fs::path path = backup.path;
    CHECK_QUIET(!path.empty());
    recovery::Start({options.kind, std::move(backup), options.project, options.encrypted, std::chrono::milliseconds(options.cost),
                     recovery::TimeNow(), options.saving},
                    pages);
    recovery::SetCopied(pages);
    return path;
}

fs::path FolderOf(const fs::path& copy) {
    std::wstring name = copy.stem().wstring();
    if (name.ends_with(L"（恢复用）")) {
        name.resize(name.size() - 5);
    }
    return copy.parent_path() / (name + L"（改过的代码）");
}

// ---------------------------------------------------------------- 照“说明.txt”做一遍

// 模拟的工程。规则和 ELinker 的工具一样：代码页和窗口合起来不能同名，窗口还在时删不掉它的程序集，删掉窗口以后程序集还在。
struct Project {
    struct Item {
        std::string name;
        bool window = false;
        std::string text;         // 窗口的是它的样子
        std::uint64_t owner = 0;  // 窗口程序集是哪个窗口的
    };
    std::map<std::uint64_t, Item> items;

    Item* Find(const std::string& name, bool window) {
        const auto found = std::ranges::find_if(items, [&](const auto& each) { return each.second.name == name && each.second.window == window; });
        return found == items.end() ? nullptr : &found->second;
    }
    bool Taken(const std::string& name) { return Find(name, true) || Find(name, false); }
    std::uint64_t KeyOf(const std::string& name, bool window) {
        const auto found = std::ranges::find_if(items, [&](const auto& each) { return each.second.name == name && each.second.window == window; });
        return found == items.end() ? 0 : found->first;
    }
    bool Add(Item item) {
        if (Taken(item.name)) {
            return false;
        }
        static std::uint64_t next = 100;
        items[++next] = std::move(item);
        return true;
    }
    bool Delete(const std::string& name, bool window) {
        const std::uint64_t key = KeyOf(name, window);
        if (key == 0 || items[key].owner != 0) {
            return false;
        }
        items.erase(key);
        for (auto& [other, item] : items) {
            item.owner = item.owner == key ? 0 : item.owner;
        }
        return true;
    }
    bool Rename(const std::string& name, const std::string& new_name, bool window) {
        Item* const item = Find(name, window);
        if (!item || Taken(new_name)) {
            return false;
        }
        item->name = new_name;
        return true;
    }
    std::vector<Page> Pages() const {
        std::vector<Page> pages;
        for (const auto& [key, item] : items) {
            pages.push_back({key, item.name, item.owner ? "窗口“" + items.at(item.owner).name + "”的程序集，不用新建，给窗口绑定事件时会自动建好" : "",
                             !item.window, item.window ? "" : item.text});
        }
        return pages;
    }
    // 比较用，不看编号。
    std::set<std::string> Content() const {
        std::set<std::string> all;
        for (const auto& [key, item] : items) {
            all.insert((item.window ? "窗口 " : "代码 ") + item.name + "：" + item.text + (item.owner ? "，属于" + items.at(item.owner).name : ""));
        }
        return all;
    }
};

// 只看说明.txt，按它写的先后一步一步做，after 不为空时只做时间晚于它的。返回工具会拒绝的步骤，全部做成了就是空的。
// 要重新做的窗口照 wanted 里的样子做，相当于照用户原来的要求。
std::string Follow(const fs::path& folder, Project& project, Project& wanted, const std::string& after = {}) {
    std::string refused;
    std::string step;
    const auto window_in = [](const std::string& text) {  // 窗口“甲” → 甲
        const std::size_t at = text.find("窗口“");
        return at == std::string::npos ? std::string() : text.substr(at + 9, text.find("”", at) - at - 9);
    };
    std::string guide = Read(folder / L"说明.txt");
    std::erase(guide, '\r');
    for (std::size_t begin = 0; begin < guide.size(); begin = guide.find('\n', begin) + 1) {
        const std::string line = guide.substr(begin, guide.find('\n', begin) - begin);
        if (!line.empty() && line[0] >= '1' && line[0] <= '9') {
            step = line.substr(3);
        }
        const std::size_t end = line.rfind("　");
        if (step.empty() || !line.starts_with("- ") || end == std::string::npos || line.substr(end + 3) <= after) {
            continue;
        }
        const std::string what = line.substr(2, end - 2);
        const std::string window = window_in(what);
        bool done = false;
        if (step.starts_with("删除")) {
            done = window.empty() ? project.Delete(what, false) : project.Delete(window, true);
        } else if (step.starts_with("改名")) {
            const std::size_t arrow = what.find(" → ");
            const std::string from = what.substr(0, arrow);
            const std::string to = what.substr(arrow + 5);
            done = window.empty() ? project.Rename(from, to, false) : project.Rename(window, window_in(to), true);
        } else if (step.starts_with("这些改动")) {
            const Project::Item* const now = wanted.Find(window, true);
            done = now && (!what.starts_with("新建") || project.Add({window, true}));
            if (Project::Item* const item = project.Find(window, true); done && item) {
                item->text = now->text;
            } else {
                done = false;
            }
        } else if (step.starts_with("新建代码页")) {
            const std::string name = what.substr(0, what.find("（"));
            const bool automatic = what.find("不用新建") != std::string::npos;
            const std::uint64_t owner = automatic ? project.KeyOf(window, true) : 0;
            done = (!automatic || owner != 0) && project.Add({name, false, {}, owner});
        } else if (step.starts_with("用文件里的内容")) {
            const std::size_t colon = what.rfind("：");
            Project::Item* const item = project.Find(what.substr(0, colon), false);
            const fs::path file = folder / FromUtf8(what.substr(colon + 3));
            done = item && fs::exists(file);
            if (done) {
                item->text = Read(file);
            }
        }
        refused += done ? "" : line + "\n";
    }
    return refused;
}

Project Sample() {
    Project project;
    project.items = {{1, {"甲", false, "甲的代码"}}, {2, {"乙", false, "乙的代码"}}, {3, {"丙", false, "丙的代码"}},
                     {4, {"窗甲", true, "窗甲的样子"}}, {5, {"窗乙", true, "窗乙的样子"}}, {6, {"窗丙", true, "窗丙的样子"}},
                     {7, {"程序集_窗甲", false, "窗甲的代码", 4}}, {8, {"程序集_窗乙", false, "窗乙的代码", 5}}};
    return project;
}

using Step = std::function<bool(Project&)>;

// 出错时工程是 live 的样子：从副本开始照说明做，每一步都做得成，做完和它一样。
bool Recovers(const fs::path& copy, Project from, Project live, const std::string& after = {}) {
    if (from.Content() == live.Content()) {
        return true;
    }
    const std::string refused = Follow(FolderOf(copy), from, live, after);
    if (refused.empty() && from.Content() == live.Content()) {
        return true;
    }
    std::printf("%s做不了的：\n%s", Read(FolderOf(copy) / L"说明.txt").c_str(), refused.c_str());
    for (const auto& [title, content] : {std::pair("照说明做完", from.Content()), std::pair("出错时", live.Content())}) {
        std::printf("%s\n", title);
        for (const std::string& each : content) {
            std::printf("    %s\n", each.c_str());
        }
    }
    return false;
}

void TestGuide(const fs::path& root) {
    const auto remove = [](const char* name) -> Step { return [=](Project& p) { return p.Delete(name, false); }; };
    const auto remove_window = [](const char* name) -> Step { return [=](Project& p) { return p.Delete(name, true); }; };
    const auto rename = [](const char* from, const char* to) -> Step { return [=](Project& p) { return p.Rename(from, to, false); }; };
    const auto rename_window = [](const char* from, const char* to) -> Step { return [=](Project& p) { return p.Rename(from, to, true); }; };
    const auto add = [](const char* name) -> Step { return [=](Project& p) { return p.Add({name, false, std::string(name) + "，新写的"}); }; };
    const auto add_window = [](const char* name) -> Step { return [=](Project& p) { return p.Add({name, true, std::string(name) + "，新画的"}); }; };
    const auto write = [](const char* name) -> Step { return [=](Project& p) { p.Find(name, false)->text += "，改过"; return true; }; };
    const std::pair<const char*, std::vector<Step>> cases[] = {
        {"删页又新建同名", {remove("甲"), add("甲")}},
        {"删页再把别的改成它的名称", {remove("甲"), rename("乙", "甲"), write("甲")}},
        {"删页、改名、原来的名称再新建", {remove("甲"), rename("乙", "甲"), add("乙")}},
        {"两页互换名称", {rename("甲", "倒手"), rename("乙", "甲"), rename("倒手", "乙"), write("甲")}},
        {"连环改名", {rename("丙", "丁"), rename("乙", "丙"), rename("甲", "乙")}},
        {"三页轮换名称", {rename("甲", "倒手"), rename("乙", "甲"), rename("丙", "乙"), rename("倒手", "丙")}},
        {"互换，工程里已经有叫临时名的", {add("临时名1"), rename("甲", "倒手"), rename("乙", "甲"), rename("倒手", "乙")}},
        {"删窗口又新建同名", {remove_window("窗甲"), add_window("窗甲")}},
        {"窗口连同程序集都换成新的", {remove_window("窗甲"), remove("程序集_窗甲"), add_window("窗甲"),
                                      [](Project& p) { return p.Add({"程序集_窗甲", false, "新的事件", p.KeyOf("窗甲", true)}); }}},
        {"删窗口再把别的改成它的名称", {remove_window("窗甲"), rename_window("窗乙", "窗甲")}},
        {"两个窗口互换名称", {rename_window("窗甲", "倒手"), rename_window("窗乙", "窗甲"), rename_window("倒手", "窗乙")}},
        {"窗口连环改名", {rename_window("窗丙", "窗丁"), rename_window("窗乙", "窗丙"), rename_window("窗甲", "窗乙")}},
        {"窗口和代码页互换名称", {rename_window("窗甲", "倒手"), rename("甲", "窗甲"), rename_window("倒手", "甲")}},
        {"删掉窗口，它的程序集改名留用", {remove_window("窗甲"), rename("程序集_窗甲", "窗甲")}},
    };
    const fs::path folder = root / L"照着做";
    for (const auto& [title, steps] : cases) {
        for (const bool every : {true, false}) {  // 每一步都记，或者用户一口气改完才记
            const Project before = Sample();
            Project live = before;
            const fs::path copy = Begin(folder, {.kind = Kind::kRecovery}, before.Pages());
            for (const Step& step : steps) {
                CHECK_QUIET(step(live));
                CHECK_QUIET(!every || recovery::Keep(live.Pages(), true));
            }
            CHECK_QUIET(recovery::Keep(live.Pages(), true));
            std::printf("%s，%s\n", title, every ? "逐步记" : "一次记");
            CHECK(Recovers(copy, before, live));
        }
    }

    // AI 改过的窗口后来改了名、换了名，要重做的也跟着改，不会混在一起。
    const Project before = Sample();
    Project live = before;
    const fs::path copy = Begin(folder, {.kind = Kind::kRecovery}, before.Pages());
    for (const char* name : {"窗甲", "窗乙", "窗丙"}) {
        live.Find(name, true)->text += std::string("，AI 改过") + name;
        recovery::Changed("改窗口“" + std::string(name) + "”");
        CHECK(recovery::Keep(live.Pages(), true));
    }
    CHECK(live.Delete("窗丙", true) && live.Rename("窗甲", "倒手", true) && live.Rename("窗乙", "窗丙", true) && live.Rename("倒手", "窗乙", true));
    CHECK(recovery::Keep(live.Pages(), true) && Recovers(copy, before, live));
    CHECK(Has(Read(FolderOf(copy) / L"说明.txt"), "先问"));  // 可能撤销过其中一些
}

// 随便改，照样每一步都做得成，做完和出错时一样。
void TestRandom(const fs::path& root) {
    const fs::path folder = root / L"随便改";
    const std::vector<std::string> names = {"甲", "乙", "丙", "丁", "窗甲", "窗乙", "窗丙"};
    int failed = 0;
    for (unsigned seed = 1; seed <= 200 && failed < 3; ++seed) {
        std::mt19937 random(seed);
        const auto pick = [&](std::size_t count) { return random() % count; };
        const Project before = Sample();
        Project live = before;
        const fs::path copy = Begin(folder, {.kind = Kind::kRecovery}, before.Pages());
        for (std::size_t left = 1 + pick(12); left > 0; --left) {
            const std::string name = names[pick(names.size())];
            const std::string other = names[pick(names.size())];
            const bool window = pick(2) == 0;
            const std::string number = std::to_string(random());
            switch (pick(6)) {
                case 0: live.Delete(name, window); break;
                case 1: live.Rename(name, other, window); break;
                case 2:  // 互换
                    if (live.Find(name, window) && live.Find(other, window) && name != other) {
                        CHECK_QUIET(live.Rename(name, "倒手", window) && live.Rename(other, name, window) && live.Rename("倒手", other, window));
                    }
                    break;
                case 3:
                    if (live.Add({name, window, number}) && window && pick(2) == 0) {
                        live.Add({"程序集_" + number, false, number, live.KeyOf(name, true)});
                    }
                    break;
                case 4:
                    if (Project::Item* const item = live.Find(name, false)) {
                        item->text = number;
                    }
                    break;
                case 5:  // AI 改窗口：改以前、改以后都记
                    if (Project::Item* const item = live.Find(name, true)) {
                        CHECK_QUIET(recovery::Keep(live.Pages(), true));
                        item->text = number;
                        recovery::Changed("改窗口“" + name + "”");
                        CHECK_QUIET(recovery::Keep(live.Pages(), true));
                    }
                    break;
            }
            CHECK_QUIET(pick(2) == 0 || recovery::Keep(live.Pages(), true));
        }
        CHECK_QUIET(recovery::Keep(live.Pages(), true));
        if (!Recovers(copy, before, live)) {
            ++failed;
            std::printf("种子 %u\n", seed);
        }
    }
    CHECK(failed == 0);
}

void TestNames(const fs::path& root) {
    CHECK(recovery::PlainName(L"甲") == L"甲");
    // 照提示把副本复制过去、没改名就打开的，不管经过几次。
    CHECK(recovery::PlainName(L"20261224-101112-013 甲（恢复用）") == L"甲");
    CHECK(recovery::PlainName(L"20261224-101112-013 20261223-101112-013 甲（保存前）（恢复用）") == L"甲");
    CHECK(recovery::PlainName(L"20261224-101112-013 甲（恢复用） - 副本") == L"甲（恢复用） - 副本");
    CHECK(recovery::PlainName(L"（恢复用）") == L"工程" && recovery::PlainName(L"2026 年报") == L"2026 年报");
    CHECK(recovery::PlainName(std::wstring(300, L'长')).size() == 60);

    const fs::path folder = root / L"名称";
    recovery::Draft draft(folder);
    CHECK(Has(ToUtf8(draft.path().wstring()), "-" + std::to_string(GetCurrentProcessId()) + ".tmp"));
    CHECK(draft.Write("开头", "结尾") && Read(draft.path()) == "开头结尾");
    CHECK(!draft.Write("别人的", {}) && !draft.problem().empty() && Read(draft.path()) == "开头结尾");  // 已经有了，不覆盖
    const recovery::Backup backup = draft.Commit(Kind::kRecovery, L"20261224-101112-013 甲（恢复用）");
    CHECK(backup.path.filename().wstring().ends_with(L" 甲（恢复用）.e") && backup.path.filename().wstring().size() == 28);
    CHECK(Read(backup.path) == "开头结尾" && FilesIn(folder) == 1);
    // 占住以后别人删不掉、也改不了名，照样可以读和复制。
    CHECK(!DeleteFileW(backup.path.c_str()) && !MoveFileW(backup.path.c_str(), (folder / L"乙.e").c_str()));
    CHECK(CopyFileW(backup.path.c_str(), (folder / L"乙.e").c_str(), TRUE));

    // 没有提交的不留下。
    {
        recovery::Draft dropped(folder);
        CHECK(dropped.Write("半", {}));
    }
    CHECK(FilesIn(folder) == 2);
    // 路径太长时照实说。
    recovery::Draft deep(root / std::wstring(200, L'深') / std::wstring(60, L'深'));
    CHECK(!deep.Write("x", {}) && deep.problem() == "路径太长");
}

void TestFiles(const fs::path& root) {
    const fs::path folder = root / L"文件";
    CHECK(recovery::Due(1, false, false));  // 还没有副本
    CHECK(Has(recovery::Advice(1), "没有改过它") && recovery::Warning().empty());

    // 用户直接打开了以前恢复用的副本，第一份备份的名称也不会和恢复用的混在一起。
    const std::vector<Page> pages = {Code(1, "程序集1", "一\r\n"), Code(2, "程序集2", "二\r\n"), Code(3, "常量"), Window(4, "主窗口")};
    const fs::path first = Begin(folder, {.name = L"20261224-101112-013 甲 乙（恢复用）"}, pages);
    CHECK(first.filename().wstring().ends_with(L" 甲 乙.e"));
    const fs::path code = FolderOf(first);
    CHECK(!recovery::Due(1, false, true));  // 没到时间
    CHECK(recovery::Due(1, true, false));   // 刚设了密码，要换成加密的
    CHECK(recovery::Due(2, false, false));  // 换了工程
    CHECK(!Has(recovery::Advice(1), "说明.txt"));

    // 编译以前只要变过就换，不管隔了多久。
    CHECK(!recovery::Due(1, false, false, When::kBeforeCompile) && recovery::Due(1, false, true, When::kBeforeCompile));

    // 没变的不写，变了的原样写出来，再加一份说明。
    CHECK(recovery::Keep({pages[0], Code(2, "程序集2", "二改\r\n"), pages[2], pages[3]}, true));
    CHECK(FilesIn(code) == 2 && Read(code / L"程序集2.txt") == "二改\r\n");
    CHECK(recovery::Due(1, false, false, When::kBeforeCompile));
    std::string advice = recovery::Advice(1);
    CHECK(Has(advice, ToUtf8(first.wstring())) && Has(advice, ToUtf8(code.wstring())) && Has(advice, "说明.txt"));
    CHECK(Has(recovery::Advice(2), "没有改过它"));  // 出错的是后来打开的另一个工程
    // 只给一页时，别的不动。
    CHECK(recovery::Keep({Code(1, "程序集1", "一改\r\n")}, false) && FilesIn(code) == 3);
    // 写成过文件的，变回去了也留着：用户中间可能存过盘。
    CHECK(recovery::Keep({Code(1, "程序集1", "一\r\n")}, false) && Read(code / L"程序集1.txt") == "一\r\n");

    // 改名、新增、删除都写在说明里。
    recovery::Changed("改窗口“主窗口”");
    recovery::Changed("加入图片“标志”");
    CHECK(recovery::Keep({Code(2, "新名", "二改\r\n"), Code(5, "新类", "五\r\n", "类"), Code(3, "常量", "三"), Window(4, "登录"),
                          Window(6, "设置")}, true));
    CHECK(FilesIn(code) == 4 && !fs::exists(code / L"程序集1.txt") && !fs::exists(code / L"程序集2.txt"));
    CHECK(Read(code / L"新名.txt") == "二改\r\n" && Read(code / L"新类.txt") == "五\r\n");
    std::string guide = Read(code / L"说明.txt");
    std::printf("%s\n", guide.c_str());
    for (const char* part : {"- 程序集2 → 新名　", "- 窗口“主窗口” → 窗口“登录”　", "- 改窗口“登录”　", "- 加入图片“标志”　",
                             "- 新建窗口“设置”　", "- 新类（类）　", "- 新名：新名.txt　", "- 新类：新类.txt　", "- 常量：常量.txt　",
                             "- 程序集1　", "甲 乙.e”"}) {
        CHECK(Has(guide, part));
    }
    CHECK(!Has(guide, "主窗口”　") && std::ranges::count(guide, '\n') == std::ranges::count(guide, '\r'));
    // 新增的又删掉了就不提；删掉的撤销回来，也不再说要删。
    CHECK(recovery::Keep({pages[0], Code(2, "新名", "二改\r\n"), Code(3, "常量", "三")}, true));
    guide = Read(code / L"说明.txt");
    CHECK(!Has(guide, "新类") && !Has(guide, "设置") && !Has(guide, "程序集1") && !Has(guide, "改窗口") && Has(guide, "- 窗口“主窗口”　"));
    // 程序集可以和固定的表、说明同名，也可能是 Windows 不允许的文件名。
    CHECK(recovery::Keep({Code(7, "常量", "五"), Code(8, "说明", "六"), Code(9, "con", "七")}, false) && FilesIn(code) == 6);
    CHECK(Has(Read(code / L"说明.txt"), "- 说明：说明~2.txt"));

    // 写不进去时照实说，下次还会再写；内容变回原来的样子以后也不再报。
    CHECK(fs::create_directory(code / L"再一个.txt"));
    CHECK(!recovery::Keep({Code(10, "再一个", "八")}, false) && Has(recovery::Advice(1), "没有全部留下"));
    CHECK(Has(recovery::Warning(), "没能") && Has(recovery::Warning(), "存盘") && !Has(recovery::Warning(), "磁盘满了"));
    CHECK(fs::remove(code / L"再一个.txt") && recovery::Keep({Code(10, "再一个", "八")}, false));
    CHECK(recovery::Warning().empty() && !Has(recovery::Advice(1), "没有全部留下"));
    recovery::Missed("易语言正忙");
    CHECK(Has(recovery::Warning(), "易语言正忙"));
    recovery::ProjectSaved();
    CHECK(recovery::Warning().empty());

    // 换新的副本：打开工程后的第一份留着，它的代码文件夹不要了；再换时，上一份恢复用的也不要了。
    const fs::path second = Begin(folder, {.kind = Kind::kRecovery, .cost = 0}, pages);
    CHECK(fs::exists(first) && !fs::exists(code) && fs::exists(second));
    CHECK(!recovery::Due(1, false, false) && recovery::Due(1, false, true));
    const fs::path third = Begin(folder, {.kind = Kind::kRecovery, .cost = 0}, pages);
    CHECK(fs::exists(first) && !fs::exists(second) && fs::exists(third));

    // 名称很长时文件名截短，不会写不进去。
    CHECK(recovery::Keep({Code(1, std::string(180, 'p'), "长")}, false) && FilesIn(FolderOf(third)) == 2);

    // 设了密码：没加密的副本和代码都删掉，以后只有加密的副本，文字和页名都不写。
    const fs::path fourth = Begin(folder, {.kind = Kind::kRecovery, .encrypted = true}, pages);
    CHECK(!fs::exists(third) && !fs::exists(FolderOf(third)) && fs::exists(fourth));
    recovery::Changed("改窗口“秘密”");
    CHECK(recovery::Keep({Code(1, "秘密", "秘密")}, true) && !fs::exists(FolderOf(fourth)));
    CHECK(Has(recovery::Advice(1), "同样的密码") && !Has(recovery::Advice(1), "秘密") && recovery::Warning().empty());
    recovery::Postpone("磁盘满了");
    CHECK(Has(recovery::Warning(), "磁盘满了"));  // 除了副本没有别的，换不成就要说

    // 换了工程，前一个工程的留着。
    const fs::path other = Begin(folder, {.project = 2, .name = L"丙"}, pages);
    CHECK(fs::exists(fourth) && fs::exists(other) && fs::exists(first));
}

// 有代码文件里没有的改动时，换得勤一些。
void TestIntervals(const fs::path& root) {
    Begin(root / L"间隔", {.cost = 4}, {});
    CHECK(!recovery::Due(1, false, true));
    Sleep(250);  // 4 毫秒的 50 倍到 200 倍之间
    CHECK(!recovery::Due(1, false, true));
    recovery::Changed("改窗口“甲”");
    CHECK(recovery::Due(1, false, true));
    recovery::Postpone("磁盘满了");
    CHECK(!recovery::Due(1, false, true) && Has(recovery::Warning(), "磁盘满了"));
    // 密码变了要马上换；换不成也按间隔重试。
    Begin(root / L"间隔", {}, {});
    CHECK(recovery::Due(1, true, false));
    recovery::Postpone("磁盘满了");
    CHECK(!recovery::Due(1, true, true));
}

// 副本被别的程序删掉以后。
void TestLost(const fs::path& root) {
    const fs::path folder = root / L"丢失";
    const std::vector<Page> pages = {Code(1, "程序集1", "一"), Code(2, "程序集2", "二", "类"), Window(4, "主窗口")};
    const fs::path first = Begin(folder, {}, pages);
    // 占着的删不掉，这里用一个从来没有写出来过的副本代替。
    recovery::Start({Kind::kRecovery, {folder / L"20991224-101112-013 甲 乙（恢复用）.e", {}}, 1, false, std::chrono::milliseconds(100000),
                     recovery::TimeNow(), {}},
                    pages);
    recovery::SetCopied(pages);
    CHECK(!recovery::Due(1, false, true) && !recovery::Due(1, false, false));  // 也要隔一段时间，不能每次写入都重新导出
    std::string advice = recovery::Advice(1);
    CHECK(Has(advice, "不见了") && Has(advice, ToUtf8(first.wstring())) && !Has(advice, "没有改过它"));
    // 只给一页时不够，要全部的页；没变的也写出来。
    CHECK(!recovery::Keep({Code(1, "程序集1", "一改")}, false));
    CHECK(recovery::Keep({Code(1, "程序集1", "一改"), pages[1], pages[2]}, true));
    const fs::path code = folder / L"20991224-101112-013 甲 乙（改过的代码）";
    CHECK(Read(code / L"程序集1.txt") == "一改" && Read(code / L"程序集2.txt") == "二");
    CHECK(Has(Read(code / L"说明.txt"), "全部代码页") && Has(Read(code / L"说明.txt"), ToUtf8(first.filename().wstring())));
    CHECK(Has(Read(code / L"说明.txt"), "- 程序集2（类）：程序集2.txt"));
    advice = recovery::Advice(1);
    CHECK(Has(advice, "全部代码") && Has(advice, ToUtf8(code.wstring())) && Has(recovery::Warning(), "不见了"));
    std::printf("%s\n", advice.c_str());
}

std::string Gbk(const fs::path& path) {
    return ToGbk(path.wstring());
}

// 从“……晚于 2026-12-24 12:00:00”里取出时间。
std::string After(const std::string& advice) {
    constexpr std::string_view kWords = "只补时间晚于 ";
    const std::size_t at = advice.find(kWords);
    return at == std::string::npos ? std::string() : advice.substr(at + kWords.size(), 19);
}

// 写文件，再把它的修改时间拨快或拨慢几个小时，装成网络盘的时钟不准。
void Save(const fs::path& file, std::string_view text, int hours = 0) {
    CHECK_QUIET(Write(file, text));
    std::error_code error;
    fs::last_write_time(file, fs::last_write_time(file, error) + std::chrono::hours(hours), error);
    CHECK_QUIET(!error);
}

// 在这个易语言里存过盘。
void TestSaved(const fs::path& root) {
    const fs::path folder = root / L"存盘";
    const fs::path source = root / L"我的 工程.e";
    for (const int hours : {0, 3, -3}) {  // 文件上的时间可能比本机快或慢
        std::printf("文件上的时间差 %d 小时\n", hours);
        Save(source, "旧", hours);
        project::SaveMark mark{Gbk(source), 7, false};
        const Project before = Sample();
        Project live = before;
        const fs::path copy = Begin(folder, {.saving = mark}, before.Pages());
        const auto keep = [&] {
            recovery::CheckSaved(1, mark);
            CHECK_QUIET(recovery::Keep(live.Pages(), true));
        };
        CHECK(live.Rename("甲", "倒手", false) && live.Rename("乙", "甲", false) && live.Rename("倒手", "乙", false));
        live.Find("丙", false)->text = "AI 写的";
        keep();
        CHECK(!Has(recovery::Advice(1), "存过盘") && Has(recovery::Advice(1), ToUtf8(FolderOf(copy).wstring())));
        // 万一易语言直接没了，说明里也要写着：以后再存过盘的，就都在原来的文件里。
        CHECK(Has(Read(FolderOf(copy) / L"说明.txt"), "又在同一个易语言里存过盘"));

        live.Find("丙", false)->text = "用户接着改的";
        const Project saved = live;
        Save(source, "新，长一点", hours);
        mark.position = 90;
        // 出错那一刻才看出来存过盘：都在里面了，不能再拿旧的代码页盖掉用户后来改的。
        recovery::CheckSaved(1, mark);
        std::string advice = recovery::Advice(1);
        CHECK(Has(advice, "先用原来的工程文件：" + ToUtf8(source.wstring())) && After(advice).empty() && !Has(advice, "没有发现"));
        CHECK(advice.find(ToUtf8(source.wstring())) < advice.find(ToUtf8(copy.wstring())) && Has(advice, "打不开或者内容不对"));
        CHECK(Has(advice, ToUtf8(FolderOf(copy).wstring())));  // 总要写出来
        if (hours == 0) {
            std::printf("%s\n", advice.c_str());
        }

        // 存盘以后马上又改，同一秒也分得清。
        live.Find("甲", false)->text = "存盘以后改的";
        keep();
        CHECK(live.Add({"丁", false, "存盘以后加的"}));
        keep();
        advice = recovery::Advice(1);
        CHECK(Has(advice, "先用原来的工程文件") && !After(advice).empty() && Has(advice, ToUtf8(FolderOf(copy).wstring())));
        CHECK(Has(Read(FolderOf(copy) / L"说明.txt"), "只补时间晚于 " + After(advice)) && Has(Read(FolderOf(copy) / L"说明.txt"), "list_pages"));
        CHECK(Recovers(copy, saved, live, After(advice)) && Recovers(copy, before, live));
        if (hours == 0) {
            std::printf("%s\n%s\n", advice.c_str(), Read(FolderOf(copy) / L"说明.txt").c_str());
        }

        // 再存一次，之后又被别的程序换掉：不能再说一定用原来的。
        Save(source, "又存", hours);
        mark = {mark.path, 90, true};
        recovery::CheckSaved(1, mark);  // 撤销记录太长，丢过开头
        mark.forced = false;
        recovery::CheckSaved(1, mark);
        CHECK(Has(recovery::Advice(1), "先用原来的工程文件"));
        Save(source, "Git 切换的", hours - 1);
        CHECK(Has(recovery::Advice(1), "请先问用户"));
    }

    // 在那以后又换了副本，还是用副本。
    project::SaveMark mark{Gbk(source), 90, false};
    Begin(folder, {.kind = Kind::kRecovery, .saving = mark}, {});
    CHECK(!Has(recovery::Advice(1), "存过盘") && !Has(recovery::Advice(1), "先问"));
    // 另存成了别的文件。
    const fs::path renamed = root / L"另存的.e";
    Save(renamed, "新");
    mark.path = Gbk(renamed);
    recovery::CheckSaved(1, mark);
    CHECK(Has(recovery::Advice(1), "先用原来的工程文件：" + ToUtf8(renamed.wstring())));
    // 出错时读不出路径，沿用以前的。
    recovery::CheckSaved(1, {{}, mark.position, false});
    CHECK(Has(recovery::Advice(1), "先用原来的工程文件：" + ToUtf8(renamed.wstring())));
    // 原来的文件不见了，只能用副本。
    CHECK(fs::remove(renamed) && !Has(recovery::Advice(1), "原来的工程文件：") && Has(recovery::Advice(1), "已经自动留了一份"));
    // 有密码时，存盘以后的改动没有留下，要说清楚；页名和窗口名一个也不能写。
    Begin(folder, {.kind = Kind::kRecovery, .encrypted = true, .saving = {Gbk(source), 90, false}}, {Code(1, "秘密")});
    recovery::Changed("改窗口“秘密”");
    CHECK(recovery::Keep({Code(1, "秘密", "秘密")}, true));
    Save(source, "又新");
    recovery::CheckSaved(1, {Gbk(source), 91, false});
    const std::string advice = recovery::Advice(1);
    CHECK(Has(advice, "先用原来的工程文件") && Has(advice, "没有留下") && Has(advice, "同样的密码") && !Has(advice, "秘密"));
}

// 原来的文件变了，看不出是不是在这个易语言里存的盘。
void TestUnknownSave(const fs::path& root) {
    const fs::path folder = root / L"别的程序";
    const fs::path source = root / L"共用的.e";
    for (const int hours : {0, 3, -3}) {
        Save(source, "旧", hours);
        const project::SaveMark mark{Gbk(source), 7, false};
        const Project before = Sample();
        Project live = before;
        const fs::path copy = Begin(folder, {.saving = mark}, before.Pages());
        live.Find("甲", false)->text = "改一";
        recovery::CheckSaved(1, mark);
        CHECK(recovery::Keep(live.Pages(), true));
        const Project disk = live;
        Save(source, "别的程序写的", hours);
        std::string advice = recovery::Advice(1);
        // 两种情况各用哪一份都说清楚，代码文件夹在哪里也要说。
        for (const std::string& part : {std::string("请先问用户"), std::string("另一个易语言"), std::string("说不准"), ToUtf8(source.wstring()),
                                        ToUtf8(copy.wstring()), ToUtf8(FolderOf(copy).wstring())}) {
            CHECK(Has(advice, part));
        }
        CHECK(!Has(advice, "没有发现") && After(advice).empty());
        // 接着改：是用户存的盘，就只补后来的；不是，就从副本全部补。
        live.Find("乙", false)->text = "改二";
        recovery::CheckSaved(1, mark);
        CHECK(recovery::Keep(live.Pages(), true));
        advice = recovery::Advice(1);
        const std::string guide = Read(FolderOf(copy) / L"说明.txt");
        CHECK(!After(advice).empty() && After(guide) == After(advice) && Has(guide, "先问用户"));
        CHECK(Recovers(copy, disk, live, After(advice)) && Recovers(copy, before, live));
        if (hours == 0) {
            std::printf("%s\n%s\n", advice.c_str(), guide.c_str());
        }
        // 后来确实在这个易语言里存了盘。
        Save(source, "用户存的", hours);
        recovery::CheckSaved(1, {mark.path, 55, false});
        CHECK(Has(recovery::Advice(1), "先用原来的工程文件") && !Has(recovery::Advice(1), "请先问用户"));
    }
    // 网络盘断开一会儿又接上，不算变过。
    const project::SaveMark mark{Gbk(source), 55, false};
    Begin(folder, {.kind = Kind::kRecovery, .saving = mark}, {});
    fs::rename(source, root / L"断开");
    recovery::CheckSaved(1, mark);
    fs::rename(root / L"断开", source);
    recovery::CheckSaved(1, mark);
    CHECK(!Has(recovery::Advice(1), "请先问用户"));
}

// 没能留下改动的提醒：用户存过盘、换了工程以后就不要再说。
void TestWarning(const fs::path& root) {
    const fs::path folder = root / L"提醒";
    const fs::path source = root / L"提醒.e";
    Save(source, "旧");
    project::SaveMark mark{Gbk(source), 0, false};
    Begin(folder, {.saving = mark}, {Window(1, "甲")});
    recovery::Changed("改窗口“甲”");
    recovery::Missed("易语言正忙");
    recovery::Postpone("磁盘满了");
    CHECK(Has(recovery::Warning(), "易语言正忙"));
    recovery::CheckSaved(1, mark);
    CHECK(!recovery::Warning().empty());
    mark.position = 5;
    recovery::CheckSaved(1, mark);
    CHECK(recovery::Warning().empty());
    // 存盘以后又没换成副本：没有新的改动就不用说，有才说。
    recovery::Postpone("磁盘满了");
    CHECK(recovery::Warning().empty());
    recovery::Changed("改窗口“甲”");
    CHECK(Has(recovery::Warning(), "磁盘满了"));
    // 用 save_project 存的。
    recovery::ProjectSaved();
    CHECK(recovery::Warning().empty() && Has(recovery::Advice(1), "先用原来的工程文件"));
    recovery::Missed("易语言正忙");
    CHECK(!recovery::Warning().empty());
    recovery::CheckSaved(2, {});
    CHECK(recovery::Warning().empty());
}

// 改了名的页，新文件写不进去时，旧的还在，说明里也写着它。
void TestRenamedFile(const fs::path& root) {
    const fs::path copy = Begin(root / L"改名", {}, {Code(1, "甲", "一")});
    const fs::path code = FolderOf(copy);
    CHECK(recovery::Keep({Code(1, "甲", "二")}, true) && Read(code / L"甲.txt") == "二");
    CHECK(fs::create_directory(code / L"乙.txt"));  // 占住新文件的位置
    CHECK(!recovery::Keep({Code(1, "乙", "三")}, true));
    CHECK(Read(code / L"甲.txt") == "二" && Has(Read(code / L"说明.txt"), "- 甲 → 乙　") && Has(Read(code / L"说明.txt"), "- 乙：甲.txt　"));
    CHECK(Has(recovery::Warning(), "没能"));
    CHECK(recovery::Keep({Code(1, "乙", "三")}, true) && Has(Read(code / L"说明.txt"), "- 乙：甲.txt　") && Read(code / L"甲.txt") == "三");
    CHECK(recovery::Keep({Code(1, "丙", "三")}, true) && Read(code / L"丙.txt") == "三" && !fs::exists(code / L"甲.txt"));
}

void TestPrune(const fs::path& root) {
    const fs::path folder = root / L"清理";
    fs::create_directories(folder);
    const auto name = [&](int number, const wchar_t* ending) {
        wchar_t text[64];
        swprintf_s(text, L"20991224-1000%02d-000 甲%s", number, ending);  // 用将来的时间，免得被当成用户后来改过的
        return folder / text;
    };
    for (int i = 0; i < 14; ++i) {
        CHECK_QUIET(Write(name(i, L".e")) && Write(name(20 + i, L"（保存前）.e")) && Write(name(40 + i, L"（恢复用）.e")));
        CHECK_QUIET(fs::create_directory(name(40 + i, L"（改过的代码）")) && Write(name(40 + i, L"（改过的代码）") / L"甲.txt"));
    }
    // 告诉过用户的单独算；用户在里面接着工作过的和别的文件不动。
    CHECK(Write(name(0, L"（出错说明）.txt")) && Write(name(40, L"（出错说明）.txt")));
    CHECK(Write(folder / L"20200101-000000-000 甲（恢复用）.e", "用户改过") && Write(folder / L"我自己放的.e") && Write(folder / L"说明.tmp"));
    const recovery::Hold used(name(41, L"（恢复用）.e"));  // 别的易语言正在用，最旧的之一
    const recovery::Hold used_folder(name(42, L"（改过的代码）"));
    CHECK(used && used_folder);
    recovery::Prune(folder);
    CHECK(Count(folder, L"甲.e") == 11 && fs::exists(name(0, L".e")) && !fs::exists(name(3, L".e")) && fs::exists(name(4, L".e")));
    CHECK(Count(folder, L"（保存前）") == 10);
    CHECK(fs::exists(name(40, L"（恢复用）.e")) && fs::exists(name(40, L"（改过的代码）") / L"甲.txt"));
    CHECK(fs::exists(name(41, L"（恢复用）.e")) && fs::exists(name(41, L"（改过的代码）") / L"甲.txt"));
    CHECK(fs::exists(name(42, L"（恢复用）.e")) && fs::exists(name(42, L"（改过的代码）") / L"甲.txt"));
    CHECK(!fs::exists(name(48, L"（恢复用）.e")) && !fs::exists(name(48, L"（改过的代码）")) && fs::exists(name(49, L"（恢复用）.e")));
    CHECK(Count(folder, L"（恢复用）") == 9);  // 最近 5 份、告诉过的 1 份、正在用的 2 份、用户改过的 1 份
    CHECK(fs::exists(folder / L"我自己放的.e") && fs::exists(folder / L"说明.tmp"));

    // 刚写好的那份，时间比别的都旧也不会被自己清掉。
    recovery::Draft draft(folder);
    CHECK(draft.Write("新", {}));
    const recovery::Backup fresh = draft.Commit(Kind::kFirst, L"甲");
    CHECK(fs::exists(fresh.path) && fresh.path.filename().wstring() < name(0, L".e").filename().wstring());

    CHECK(!recovery::EditedByUser(fresh.path) && recovery::EditedByUser(folder / L"20200101-000000-000 甲（恢复用）.e"));
    CHECK(!recovery::EditedByUser(folder / L"没有这个文件.e") && !recovery::EditedByUser(name(49, L"（改过的代码）")));
}

// 几个易语言同时写：每一份都完整，谁也不会删掉别人正在用的。子进程就是一个易语言。
int RunChild(const fs::path& folder, int number) {
    const std::string mine = std::string(200000, static_cast<char>('a' + number));
    const std::vector<Page> pages = {Code(1, "甲", mine.substr(0, 1000))};
    const ULONGLONG end = GetTickCount64() + 4000;
    int rounds = 0;
    for (std::uint32_t project = 1; GetTickCount64() < end; ++project) {
        for (const Kind kind : {Kind::kFirst, Kind::kRecovery, Kind::kRecovery}) {
            recovery::Draft draft(folder);
            CHECK_QUIET(draft.Write(mine, "尾"));
            recovery::Backup backup = draft.Commit(kind, L"同名");
            const fs::path path = backup.path;
            CHECK_QUIET(!path.empty());
            recovery::Start({kind, std::move(backup), project, false, std::chrono::milliseconds(1), recovery::TimeNow(), {}}, pages);
            CHECK_QUIET(recovery::Keep({Code(1, "甲", mine.substr(0, 2000))}, false));
            Sleep(3);
            CHECK_QUIET(Read(path) == mine + "尾" && Read(FolderOf(path) / L"甲.txt") == mine.substr(0, 2000));
            ++rounds;
        }
    }
    std::printf("子进程 %d：%d 份\n", number, rounds);
    return g_failures;
}

void TestProcesses(const fs::path& root) {
    const fs::path folder = root / L"同时";
    wchar_t self[MAX_PATH];
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    PROCESS_INFORMATION children[3]{};
    for (int i = 0; i < 3; ++i) {
        std::wstring command = L"\"" + std::wstring(self) + L"\" --child \"" + folder.wstring() + L"\" " + std::to_wstring(i);
        STARTUPINFOW startup{.cb = sizeof(startup)};
        CHECK(CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &children[i]));
    }
    for (const PROCESS_INFORMATION& child : children) {
        DWORD code = 1;
        CHECK(WaitForSingleObject(child.hProcess, 60000) == WAIT_OBJECT_0 && GetExitCodeProcess(child.hProcess, &code) && code == 0);
        CloseHandle(child.hThread);
        CloseHandle(child.hProcess);
    }
    // 都退出以后没有人占着，再清理一次就回到上限。
    recovery::Prune(folder);
    CHECK(Count(folder, L"同名.e") <= 10 && Count(folder, L"（恢复用）") <= 5 && Count(folder, L".tmp") == 0);
    CHECK(FilesIn(folder) <= 30);
}

void TestAdvice(const fs::path& root) {
    CHECK(recovery::CrashAdvice().empty());  // 没有出过错
    CHECK(!project::CrashedIn());
    std::string text = recovery::Advice(9);
    for (const char* part : {"不要按“保存”", "请选“否”", "另存为", "新的文件名", "重新打开"}) {
        CHECK(Has(text, part));
    }
    CHECK(!Has(text, "请保存工程"));

    // 说明在第一次出错时定下来，旁边也留一份；以后恢复文件和说明都不再变。所以要放在最后测。
    const fs::path source = root / L"出错的.e";
    CHECK(Write(source, "旧"));
    const fs::path folder = root / L"出错";
    const fs::path copy = Begin(folder, {.kind = Kind::kRecovery, .project = 9, .saving = {Gbk(source), 0, false}}, {Code(1, "甲", "一")});
    CHECK(recovery::Keep({Code(1, "甲", "改")}, true));
    text = recovery::ReportCrash(9);
    std::printf("%s\n", text.c_str());
    std::wstring note = copy.wstring();
    note.replace(note.find(L"（恢复用）.e"), 7, L"（出错说明）.txt");
    CHECK(Has(text, ToUtf8(copy.wstring())) && Has(text, ToUtf8(note.substr(note.rfind(L'\\') + 1))) && Has(Read(note), ToUtf8(copy.wstring())));
    Sleep(20);
    CHECK(Write(source, "用户出错以后存的"));
    CHECK(recovery::ReportCrash(9) == text);
    CHECK(!recovery::Keep({Code(1, "甲", "又改")}, true) && Read(FolderOf(copy) / L"甲.txt") == "改");
    // 出错以后用户可能拿损坏的内容存过盘，说明里不能再说“存过盘就用原来的”。
    CHECK(!Has(Read(FolderOf(copy) / L"说明.txt"), "存过盘"));
    recovery::Missed("不该再记");
    Begin(folder, {.kind = Kind::kRecovery, .project = 9}, {});
    CHECK(fs::exists(copy) && fs::exists(FolderOf(copy)) && recovery::ReportCrash(9) == text);
}

// 期望的内容取自 IDE 自己存出来的文件：从程序树里打开第一个程序集，再保存。
void TestOpenPage() {
    const auto field = [](std::string_view text, std::size_t at) {
        std::uint32_t value = 0;
        std::memcpy(&value, text.data() + at, 4);
        return value;
    };
    std::string end(100, '\0');
    const auto put = [&](std::size_t at, std::uint32_t value) { std::memcpy(end.data() + at, &value, 4); };
    put(0, 0x15117319);
    put(4, 0x07007319 ^ 0x0B);
    put(8, 0x07007319);
    put(8 + 0x24, 0x0B);
    CHECK(project::OpenPageTail(end, 0) == end);
    const std::string tail = project::OpenPageTail(end, 0x09010004);
    CHECK(tail.size() == 100 + 28 + 100);
    CHECK(field(tail, 0) == 0x15117319 && field(tail, 4) == 0x1E3763C4 && field(tail, 8) == 0x09007319);
    CHECK(field(tail, 8 + 0x24) == 0x0B && field(tail, 8 + 0x28) == 1 && field(tail, 8 + 0x2C) == 0x017FFB1C &&
          field(tail, 8 + 0x30) == 28);
    CHECK(tail.substr(100, 28) ==
          std::string("\0\0\0\0\x14\0\0\0\x01\x04\0\x01\x09\xFF\xFF\0\0\0\x80\0\0\0\0\0\0\0\0\0", 28));
    const std::string_view last = std::string_view(tail).substr(128);
    CHECK(field(last, 4) == (0x07007319 ^ 0x0C) && field(last, 8) == 0x07007319 && field(last, 8 + 0x24) == 0x0C);

    // 导出的内容要完整，结束段后面不能再有数据：别的段都从它前面截断。
    const auto accepted = [&](std::uint32_t size) {
        std::string whole = std::string("CNWT") + "EPRG" + end + std::string(size, 'x');
        std::memcpy(whole.data() + 8 + 8 + 0x30, &size, 4);
        const HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, whole.size());
        std::memcpy(GlobalLock(memory), whole.data(), whole.size());
        GlobalUnlock(memory);
        try {
            const project::Image image(memory);
            return image.bytes().size() + image.tail().size() == whole.size();
        } catch (const project::Error&) {
            return false;
        }
    };
    CHECK(accepted(0) && !accepted(8));
}

}  // namespace

int wmain(int count, wchar_t** arguments) {
    if (count == 4 && std::wstring_view(arguments[1]) == L"--child") {
        return RunChild(arguments[2], _wtoi(arguments[3]));
    }
    const TestData data;
    TestNames(data.path);
    TestFiles(data.path);
    TestIntervals(data.path);
    TestLost(data.path);
    TestGuide(data.path);
    TestRandom(data.path);
    TestSaved(data.path);
    TestUnknownSave(data.path);
    TestWarning(data.path);
    TestRenamedFile(data.path);
    TestPrune(data.path);
    TestProcesses(data.path);
    TestOpenPage();
    TestAdvice(data.path);
    return Failures();
}
