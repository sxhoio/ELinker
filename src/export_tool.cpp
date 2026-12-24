// export_project 里接到 IDE 上的部分：先逐页读完，再交给 export_files 写盘。只读，不改工程、不切换界面。
#include "export_tool.h"

#include <algorithm>
#include <filesystem>
#include <memory>
#include <mutex>
#include <set>

#include "arguments.h"
#include "export_files.h"
#include "form_tool.h"
#include "ide.h"
#include "ide/checks.h"
#include "ide/code_text.h"
#include "ide/gbk.h"
#include "ide/project.h"
#include "ide/record_format.h"
#include "ide/record_store.h"
#include "ide/workspace.h"
#include "text.h"
#include "tool_support.h"

using nlohmann::json;
using export_files::File;
using project::PageType;

namespace {

constexpr int kBusyRetries = 25;  // 每次隔 200 毫秒
constexpr std::size_t kListedFailures = 20;

// IDE 正忙、工程没了这类情况整个中止；其余只算当前这一项读不出来。
bool Fatal(const project::Error& error) {
    using Reason = project::Error::Reason;
    return error.reason == Reason::kBusy || error.reason == Reason::kNoProject || error.reason == Reason::kDisabled;
}

// 一次导出。每次访问 IDE 都核对还是同一次打开的工程。
struct Export {
    MainThread& main_thread;
    project::Identity identity{};
    export_files::Names names;
    std::vector<File> files;
    std::set<std::string> keep;  // 有内容没读出来的目录
    export_files::Summary summary;
    std::size_t listed = 0;  // files 里的文件，按目录计数用

    template <class Work>
    auto Read(Work work) {
        for (int attempt = 0;; ++attempt) {
            try {
                return main_thread.Call([&] {
                    if (project::GetIdentity() != identity) {
                        throw export_files::Problem("导出期间切换或关闭了工程，已中止");
                    }
                    return work();
                });
            } catch (const project::Error& error) {
                if (error.reason != project::Error::Reason::kBusy || attempt == kBusyRetries) {
                    throw;
                }
                Sleep(200);  // 用户正开着菜单之类
            }
        }
    }

    // 执行 work；读不出来时记下 item 和原因。返回是否读到了。
    template <class Work>
    bool Try(const std::string& dir, const std::string& item, Work work) {
        std::string reason;
        try {
            work();
            return true;
        } catch (const project::Error& error) {
            if (Fatal(error)) {
                throw;
            }
            reason = error.what();
        } catch (const Workspace::Problem& problem) {
            reason = problem.what();
        } catch (const ToolError& error) {
            reason = error.what();
        } catch (const export_files::Unreadable& error) {
            reason = error.what();
        }
        summary.failed.emplace_back(item, std::move(reason));
        keep.insert(dir);
        return false;
    }

    std::string Path(const char* dir, const std::string& name, const char* extension, std::string& original) {
        std::string path = names.Add(dir, name, extension);
        const std::string plain = (*dir ? std::string(dir) + "/" : std::string()) + name + extension;
        original = path == plain ? std::string() : name;
        return path;
    }

    // 读得出来且不是空的才生成文件；读不出来的占个位置，上次导出的文件留着。
    template <class Work>
    void Text(const char* dir, const std::string& name, const std::string& item, Work work) {
        File file;
        file.path = Path(dir, name, ".txt", file.name);
        file.unreadable = !Try(dir, item, [&] { file.text = work(); });
        if (file.unreadable || !file.text.empty()) {
            files.push_back(std::move(file));
        }
    }

    // 和 read_page 返回的整页一样。
    std::string Page(project::PageId id) {
        std::string raw = GbkToUtf8(Read([&] { return project::ReadPage(id); }));
        std::erase(raw, '\r');
        std::string text;
        for (const std::string_view line : code_text::Lines(raw)) {
            text += line;
            text += '\n';
        }
        return text;
    }
};

void ReadResources(Export& job, PageType type, const char* dir) {
    std::vector<project::RecordName> records;
    if (!job.Try(dir, dir, [&] { records = job.Read(project::ListRecords); })) {
        return;
    }
    std::vector<export_text::Resource> listed;
    std::vector<std::string> paths;  // 和 listed 一一对应
    job.names.Add(dir, "清单", ".txt");  // 先占住这个名字
    for (const project::RecordName& item : records) {
        if (item.type != type || item.hidden || item.name.empty()) {
            continue;
        }
        const std::string name = GbkToUtf8(item.name);
        const std::uint32_t id = item.id;
        // 文件可能很大，每次只留一个；写到它时再读一遍。
        const auto read = [&job, type, id] {
            record_format::Record record;
            if (!record_format::Split(type, job.Read([&] { return project::ReadRecord(id); }), record)) {
                throw export_files::Unreadable("内部格式和预期不同");
            }
            return record;
        };
        File file;
        export_text::Resource resource{{}, name, {}, 0, false, {}};
        const bool readable = job.Try(dir, std::string(dir) + " " + name, [&] {
            const record_format::Record record = read();
            const std::string_view data = record_format::FileOf(record);
            resource.format = record_format::FormatOf(data);
            resource.size = data.size();
            resource.is_public = record.flags & record_format::kPublic;
            resource.comment = GbkToUtf8(record.comment);
        });
        if (!readable) {
            continue;
        }
        const std::string& format = resource.format;
        const std::string extension = format == "jpeg"                         ? ".jpg"
                                      : format == "midi"                       ? ".mid"
                                      : format == "gzip"                       ? ".gz"
                                      : format == "image_list"                 ? ".imagelist"
                                      : format == "unknown" || format == "riff" ? ".bin"
                                                                                : "." + format;
        file.path = job.Path(dir, name, extension.c_str(), file.name);
        file.load = [read, format] {
            try {
                const record_format::Record record = read();
                const std::string_view data = record_format::FileOf(record);
                if (record_format::FormatOf(data) != format) {
                    throw export_files::Unreadable("导出期间内容变了，请再导出一次");
                }
                return std::string(data);
            } catch (const project::Error& error) {
                if (Fatal(error)) {
                    throw;
                }
                throw export_files::Unreadable(error.what());
            }
        };
        resource.file = file.path.substr(file.path.find('/') + 1);
        listed.push_back(std::move(resource));
        paths.push_back(file.path);
        job.files.push_back(std::move(file));
    }
    if (!listed.empty()) {
        // 清单排在这些文件后面，写到它时才知道哪些没写出来。
        const auto list = [&job, listed, paths]() mutable {
            for (std::size_t i = 0; i < listed.size(); ++i) {
                listed[i].missing = std::ranges::any_of(job.summary.failed,
                                                        [&](const auto& each) { return each.first == paths[i]; });
            }
            return export_text::Resources(listed);
        };
        job.files.push_back({std::string(dir) + "/清单.txt", {}, {}, list, false});
    }
}

void ReadModules(Export& job) {
    std::vector<modules::LibraryRef> libraries;
    std::vector<modules::Module> list;
    if (!job.Try("", "引用", [&] {
            libraries = job.Read(modules::ProjectLibraries);
            list = job.Read(modules::ListModules);
        })) {
        job.keep.insert("模块");
        return;
    }
    for (modules::LibraryRef& library : libraries) {
        library.file = GbkToUtf8(library.file);
        library.name = GbkToUtf8(library.name);
    }
    std::vector<export_text::ModuleRef> refs;
    for (std::size_t i = 0; i < list.size(); ++i) {
        const std::string name = GbkToUtf8(list[i].name);
        const std::filesystem::path path = FromUtf8(GbkToUtf8(list[i].path));
        std::error_code error;
        export_text::ModuleRef ref{name, ToUtf8(path.wstring()), std::filesystem::exists(path, error), {}};
        // 模块工程名读不出来时用文件名。
        const std::string title = name.empty() ? ToUtf8(path.stem().wstring()) : name;
        commands::ModuleContents contents;
        const std::size_t before = job.files.size();
        job.Text("模块", title, "模块 " + title, [&] {
            contents = job.Read([&] { return commands::ListModule(static_cast<int>(i)); });
            if (contents.unreadable) {
                job.summary.failed.emplace_back("模块 " + title, std::to_string(contents.unreadable) + " 项内容读不出来");
            }
            return export_text::Module(title, contents);
        });
        if (job.files.size() > before && !job.files.back().unreadable) {
            ref.file = job.files.back().path;
        }
        refs.push_back(std::move(ref));
    }
    if (std::string text = export_text::References(libraries, refs); !text.empty()) {
        job.files.push_back({"引用.txt", {}, std::move(text), {}, false});
    }
}

std::string SessionToken(project::Identity identity) {
    FILETIME created{}, unused{};
    GetProcessTimes(GetCurrentProcess(), &created, &unused, &unused, &unused);
    return std::to_string(GetCurrentProcessId()) + "-" + std::to_string(created.dwHighDateTime) + "-" +
           std::to_string(created.dwLowDateTime) + "-" + std::to_string(identity.number);
}

json Run(MainThread& main_thread, Workspace& workspace, const Tool& read_form, const std::string& folder_path) {
    static std::mutex one_at_a_time;
    const std::lock_guard lock(one_at_a_time);
    const ULONGLONG started = GetTickCount64();
    Export job{main_thread};
    const auto [identity, state] = main_thread.Call([] {
        project::State current = project::GetState();
        return std::pair(project::GetIdentity(), std::move(current));
    });
    job.identity = identity;
    const std::string project_path = GbkToUtf8(state.path);
    std::wstring folded = FromUtf8(project_path);
    CharLowerW(folded.data());
    const export_files::Project owner{project_path.empty() ? std::string() : checks::Sha256(ToUtf8(folded)),
                                      SessionToken(identity)};
    // 中止时带上已经写出了多少。
    const auto written = [&job] { return job.summary.added + job.summary.updated; };
    const auto abort = [&written](const std::string& reason) {
        return ToolError(Sentence(reason) + (written() ? "中止前已写出 " + std::to_string(written()) +
                                                             " 个文件，清单已记下，再导出到同一文件夹可以接着做。"
                                                       : std::string()));
    };
    try {
        const std::vector<project::Page> pages = job.Read(project::ListPages);
        for (const project::Page& page : pages) {
            const std::string name = page.name.empty() ? project::FixedPageName(page.id.type) : GbkToUtf8(page.name);
            switch (page.id.type) {
                case PageType::kCode:
                    job.Text("代码", name, "代码 " + name, [&] { return job.Page(page.id); });
                    break;
                case PageType::kForm:
                    job.Text("窗口", name, "窗口 " + name, [&] {
                        job.Read([] { return true; });
                        const json result = read_form.call(0, {{"form", name}, {"detail", "normal"}, {"limit", 1000000}});
                        return result.at("text").get<std::string>();
                    });
                    break;
                case PageType::kGlobalVar:
                case PageType::kDataType:
                case PageType::kDllCommand:
                    job.Text("", name, name, [&] { return job.Page(page.id); });
                    break;
                default: break;
            }
        }
        job.Text("", "常量", "常量", [&] {
            job.Read([] { return true; });
            return export_text::Constants(workspace.ReadConstants({}, true));
        });
        ReadResources(job, PageType::kPicture, "图片");
        ReadResources(job, PageType::kSound, "声音");
        ReadModules(job);
        job.Read([] { return true; });
        export_files::Write(
            std::filesystem::path(FromUtf8(folder_path)), owner, job.files, job.keep,
            [&job] { job.Read([] { return true; }); }, job.summary);
    } catch (const export_files::Problem& problem) {
        throw abort(problem.what());
    } catch (const project::Error& error) {
        if (!written()) {
            throw;
        }
        throw abort(Describe(error));
    } catch (const MainThreadBusy&) {
        if (!written()) {
            throw;
        }
        RequireNotCompiling();
        throw abort(kMainThreadBusy);
    }

    json counts = json::object();
    for (const File& file : job.files) {
        const bool failed = std::ranges::any_of(job.summary.failed, [&](const auto& each) { return each.first == file.path; });
        if (file.unreadable || failed) {
            continue;
        }
        const std::size_t slash = file.path.find('/');
        json& count = counts[slash == std::string::npos ? std::string("根目录") : file.path.substr(0, slash)];
        count = count.is_null() ? 1 : count.get<int>() + 1;
    }
    const export_files::Summary& summary = job.summary;
    json failed = json::array();
    for (std::size_t i = 0; i < summary.failed.size() && i < kListedFailures; ++i) {
        failed.push_back(JsonObject({{"item", summary.failed[i].first}, {"reason", summary.failed[i].second}}));
    }
    json result = JsonObject({{"folder", folder_path},
                              {"files", std::move(counts)},
                              {"total_bytes", summary.total_bytes},
                              {"added", summary.added},
                              {"updated", summary.updated},
                              {"removed", summary.removed},
                              {"unchanged", summary.unchanged},
                              {"failed", std::move(failed)},
                              {"elapsed_ms", GetTickCount64() - started},
                              {"project_path", OrNull(project_path)}});
    if (summary.failed.size() > kListedFailures) {
        result["failed_total"] = summary.failed.size();
    }
    return result;
}

constexpr char kDescription[] =
    "把打开的工程（含未保存的修改）导出成文本文件夹：代码、窗口、全局变量、数据类型、DLL 命令、常量、图片、声音、引用和模块的公开声明，"
    "方便通读、搜索、用 Git 对比和备份。只能导出，不能还原成 .e；改代码仍用 edit_code_item 等工具，改完要重新导出文件才是最新的。"
    "文件夹要是空的、不存在的或以前导出的；再次导出只改变化的文件，不动你自己放的文件。"
    "有密码的工程导出后是明文，长文本常量里可能有账号密钥，引用.txt 有本机路径，公开前要提醒用户检查。";

}  // namespace

Tool MakeExportTool(MainThread& main_thread) {
    const HWND ide_window = ide::MainWindow();
    // 单独的 Workspace：读窗口会记住版本，不挤掉 AI 正在用的那些。这里只读，用不到备份目录。
    auto workspace = std::make_shared<Workspace>(main_thread, ide_window, std::filesystem::path());
    std::shared_ptr<Tool> read_form;
    for (Tool& tool : MakeFormTools(main_thread, workspace)) {
        if (tool.name == "read_form") {
            read_form = std::make_shared<Tool>(std::move(tool));
        }
    }
    auto call = [&main_thread, workspace, read_form](int, const json& arguments) {
        RequireNotCompiling();
        RequireSupportedIde();
        return Explain(
            [&] { return Run(main_thread, *workspace, *read_form, arguments.at("folder_path").get<std::string>()); });
    };
    return {"export_project",
            "导出工程为文本",
            kDescription,
            std::move(call),
            schema::Object(json{{"folder_path", schema::Text("目标文件夹的完整路径，不存在就创建")}}, {"folder_path"}),
            false};
}
