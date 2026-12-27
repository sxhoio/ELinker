#include "project_router.h"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <iterator>
#include <optional>
#include <string>
#include <utility>

#include "arguments.h"
#include "file_id.h"
#include "ide_info.h"
#include "ide_title.h"
#include "instances.h"
#include "local_http.h"
#include "main_thread.h"
#include "text.h"

using nlohmann::json;
using Clock = std::chrono::steady_clock;

namespace {

constexpr char kInfoTool[] = "get_current_eide_info";
constexpr char kSaveTool[] = "save_project";
constexpr char kCompileTool[] = "compile";

// 一个打开的易语言。
struct Ide : instances::Instance {
    explicit Ide(const instances::Instance& instance)
        : Instance(instance), title(instances::WindowTitle(ide_window)), path(ProjectPath(title)) {}

    std::string Pid() const { return std::to_string(process_id); }
    // 说明里怎么称呼它。
    std::string Name() const { return "进程 " + Pid() + (path ? "（" + ToUtf8(*path) + "）" : ""); }

    std::wstring title;
    std::optional<std::wstring> path;  // 没有打开工程或者没保存过时为空
};
using Ides = std::vector<Ide>;

bool HasSameProject(const Ide& a, const Ide& b) {
    return a.port != b.port && a.path && b.path && IsSameFile(*a.path, *b.path);
}

bool IsNumber(const std::string& text) {
    return !text.empty() && std::ranges::all_of(text, [](char c) { return c >= '0' && c <= '9'; });
}

// project 指的是哪几个。纯数字是进程号；带斜杠的是完整路径，后面还可以加“@进程号”，两样都要对上；
// 其余是文件名，可以不带 .e。
Ides Find(const Ides& ides, const std::string& project) {
    Ides found;
    const auto add = [&](auto matches) {
        std::ranges::copy_if(ides, std::back_inserter(found), matches);
    };
    if (IsNumber(project)) {
        add([&](const Ide& ide) { return ide.Pid() == project; });
        return found;
    }
    std::wstring wanted = FromUtf8(project);
    std::ranges::replace(wanted, L'/', L'\\');
    if (wanted.find(L'\\') != std::wstring::npos) {
        // 相对路径不知道相对哪里，不能拿去打开文件。
        const bool absolute = wanted.starts_with(L"\\\\") || (wanted.size() > 2 && wanted[1] == L':' && wanted[2] == L'\\');
        // 路径里本来就可以有 @，只有最后一个后面的才可能是进程号。没有 @ 时 pid 是整个路径，和谁都对不上。
        const std::string pid = project.substr(project.rfind('@') + 1);
        const std::wstring path = wanted.substr(0, wanted.rfind(L'@'));
        add([&](const Ide& ide) {
            return absolute && ide.path && (IsSameFile(*ide.path, wanted) || (ide.Pid() == pid && IsSameFile(*ide.path, path)));
        });
        return found;
    }
    const auto add_named = [&](const std::wstring& name) {
        add([&](const Ide& ide) { return ide.path && EqualsIgnoreCase(ide.path->substr(ide.path->rfind(L'\\') + 1), name); });
    };
    add_named(wanted);
    if (found.empty()) {
        add_named(wanted + L".e");
    }
    return found;
}

// 列出 shown。all 是现在打开的全部，用来看哪些开着同一个工程。
json Describe(const Ides& shown, const Ides& all) {
    json list = json::array();
    for (const Ide& ide : shown) {
        json item = JsonObject({{"pid", ide.process_id},
                                {"port", ide.port},
                                {"project_path", ide.path ? json(ToUtf8(*ide.path)) : json(nullptr)},
                                {"state", ide.compiling                      ? "compiling"
                                          : IsHungAppWindow(ide.ide_window) ? "not_responding"
                                                                            : "idle"}});
        if (!ide.path) {
            item["window_title"] = ToUtf8(ide.title);
        }
        for (const Ide& other : all) {
            if (HasSameProject(ide, other)) {
                item["same_project_pids"].push_back(other.process_id);
            }
        }
        // 照抄就能指明这一个，换开别的工程以后就对不上了。
        item["project"] = !ide.path ? ide.Pid() : ToUtf8(*ide.path) + (item.contains("same_project_pids") ? "@" + ide.Pid() : "");
        list.push_back(std::move(item));
    }
    return list;
}

// 没有执行，附上相关的 IDE，AI 不用再查一次。
[[noreturn]] void Refuse(const std::string& reason, const Ides& shown, const Ides& all) {
    throw ToolError(reason, JsonObject({{"error", reason}, {"ides", Describe(shown, all)}}));
}

[[noreturn]] void Refuse(const std::string& reason, const Ides& all) {
    Refuse(reason, all, all);
}

// 工程有路径时不能只写进程号：AI 查过以后，用户可能在那里换开了别的工程，进程号却没有变。
void CheckNotOnlyPid(const Ide& target, const std::string& project, const Ides& ides) {
    if (target.path && IsNumber(project)) {
        Refuse("进程 " + project + " 里的工程有路径，不接受单独的进程号，没有执行：用户可能已经在那里换开了别的工程。"
               "请在 ides 里核对要操作的是哪个工程，再照抄它的 project。", ides);
    }
}

// 从网关端口进来、指明了 project 的，找出唯一的目标。
const Ide& Choose(const Ides& ides, const Ides& found, const std::string& project) {
    if (found.empty()) {
        Refuse(IsNumber(project)
                   ? "没有进程号是 " + project + " 的易语言，没有执行。工程名本身是纯数字时，要带上 .e 或者写完整路径。现在打开的见 ides。"
                   : "现在没有打开 project 指定的工程（" + project + "），没有执行。可能用户关掉或者换了工程，请先核对。现在打开的见 ides。",
               ides);
    }
    if (found.size() > 1) {
        const bool same = std::ranges::all_of(found, [&](const Ide& each) {
            return each.port == found[0].port || HasSameProject(each, found[0]);
        });
        Refuse(same ? "同一个工程开在几个易语言里，见 ides，没有执行。它们各改各的，后保存的会盖掉先保存的。最好请用户只留一个；"
                      "要操作其中一个，照抄 ides 里它的 project（完整路径@进程号），并且只在这一个里改。"
                    : "有几个打开的工程都叫 " + project + "，没有执行。project 请写完整路径，照抄 ides 里的 project 就行。",
               found, ides);
    }
    CheckNotOnlyPid(found[0], project, ides);
    return found[0];
}

// 标题里写的路径。不看文件在不在：可能在连不上的网络盘上，而主线程上也要用。
std::optional<std::wstring> ShownPath(const std::wstring& title) {
    return ParseProjectPath(title, [](const std::wstring&) { return true; });
}

// 对方在响应之前断开、卡住，或者自己要停止服务。
[[noreturn]] void ThrowLost(const Tool& tool, const std::string& reason) {
    throw ToolError(reason + (tool.read_only ? "没有拿到结果，请用 get_current_eide_info 核对后重试。"
                                             : "不知道这次有没有执行。不要直接重试：先用 get_current_eide_info 核对，"
                                               "再重新读取要改的内容，确认没有改过才能再做。"));
}

// 会改动 IDE 里的工程，而且确实改了。
bool ChangedProject(const Tool& tool, const json& arguments, const json& result) {
    constexpr const char* kOthers[] = {kCompileTool, kSaveTool, "debug", "export_project", "export_resource"};
    return !tool.read_only && std::ranges::find(kOthers, tool.name) == std::end(kOthers) &&
           !arguments.value("dry_run", false) && result.value("changed", json(true)) != false;
}

}  // namespace

std::vector<Tool> ProjectRouter::AddParameter(std::vector<Tool> tools) {
    for (Tool& tool : tools) {
        tool.input_schema["properties"]["project"] =
            JsonObject({{"type", "string"},
                        {"description", "操作哪个工程。开着多个易语言时必填，照抄 get_current_eide_info 列出的 project："
                                        "完整路径（也可以只写文件名），没保存过的是进程号，开了两次的是“完整路径@进程号”"}});
    }
    return tools;
}

ToolOutcome ProjectRouter::Call(const HttpRequest& request, const Tool& tool, json arguments) const {
    Ports ports = ports_();
    const bool from_gateway = request.port == instances::SharedPort();
    if (!from_gateway) {
        ports.own = request.port;  // 刚启动时可能还没有登记好
    }
    const std::string project = arguments.value("project", std::string());
    arguments.erase("project");

    // 不用选、不用核对时，不必去取标题和路径：只开着一个，或者从自己的端口来读。
    std::optional<Ides> ides;
    std::optional<Ide> here;
    if (!project.empty() || from_gateway || !tool.read_only) {
        const std::vector<instances::Instance> all = instances::List();
        // 按进程号认自己。端口在重新开始服务时会变，原来的可能已经是别的 IDE 在用。
        const auto own = std::ranges::find(all, GetCurrentProcessId(), &instances::Instance::process_id);
        if (own == all.end()) {
            // 没取到列表，或者自己刚启动、正在停止。不能当成只开着一个，否则会写进错误的工程，重名的也发现不了。
            throw ToolError("暂时查不到现在打开了哪些易语言，没有执行。请直接重试一次。");
        }
        if (!project.empty() || all.size() > 1) {
            ides.emplace(all.begin(), all.end());
            here = (*ides)[static_cast<std::size_t>(own - all.begin())];
        }
    }

    if (ides && from_gateway) {
        std::optional<Ide> target;
        if (const auto id = arguments.find("compile_id"); project.empty() && tool.name == kCompileTool && id != arguments.end()) {
            std::string compiler = id->get<std::string>();  // 编号是“进程号-时间”
            compiler.resize(std::min(compiler.find('-'), compiler.size()));
            const Ides found = IsNumber(compiler) ? Find(*ides, compiler) : Ides();
            if (found.empty()) {
                Refuse("没有这个 compile_id 的编译结果：编译它的易语言已经关闭，或者编号不对。还需要结果时重新编译。", *ides);
            }
            target = found[0];
        } else if (!project.empty()) {
            const Ides found = Find(*ides, project);
            target = Choose(*ides, found, project);
        } else if (tool.name == kInfoTool) {
            return JsonObject({{"gateway_port", request.port},
                               {"ides", Describe(*ides, *ides)},
                               {"note", "开着 " + std::to_string(ides->size()) + " 个易语言。调用其他工具时用 project 指明工程，照抄 ides 里的；"
                                        "带 project 调用本工具，返回那一个的详细信息。"}});
        } else if (ides->size() > 1) {
            Refuse("开着 " + std::to_string(ides->size()) + " 个易语言，没有说明操作哪一个，没有执行。"
                   "请加上 project，照抄 ides 里那一个的。", *ides);
        }
        if (target && target->process_id != GetCurrentProcessId()) {
            return Forward(request, tool, target->port, target->Name());
        }
    } else if (!project.empty()) {
        if (Find({*here}, project).empty()) {
            Refuse("进程 " + std::to_string(GetCurrentProcessId()) + " 现在打开的不是 project 指定的工程（" + project + "），没有执行。可能用户刚换了工程，请先核对，"
                   "现在打开的见 ides。端口 " + std::to_string(ports.own) + " 只能操作这一个易语言，操作别的请连网关端口 " +
                   std::to_string(instances::SharedPort()) + "。", *ides);
        }
        CheckNotOnlyPid(*here, project, *ides);
    }

    // 从这里起由自己处理。找到目标以后用户还可能换工程，所以到主线程动手之前再核对一次。
    // 没保存过的工程没有路径，就看它是不是仍然没有。
    if (here && !project.empty()) {
        RequestScope::Expect([window = here->ide_window, path = here->path, shown = ShownPath(here->title)] {
            const std::wstring title = instances::WindowTitle(window);
            if (path ? title.find(L" - " + *path + L" [") == std::wstring::npos : ShownPath(title) != shown) {
                throw ToolError("用户刚刚关掉或者换了工程，没有执行。请用 get_current_eide_info 核对后再试。");
            }
        });
    }
    std::string others;
    if (here && !tool.read_only) {
        for (const Ide& ide : *ides) {
            if (HasSameProject(*here, ide)) {
                others += (others.empty() ? "" : "、") + ide.Pid();
            }
        }
        if (!others.empty() && tool.name == kSaveTool) {
            Refuse("同一个工程还开在进程 " + others + " 里，没有保存，文件没有变。两边的修改不会合并，保存会盖掉另一边存过的内容。"
                   "请让用户决定留下哪一个，关掉另一个以后再保存。", *ides);
        }
    }
    json result = tool.call(ports.own, arguments);
    if (tool.name == kInfoTool) {
        result["gateway_port"] = ports.gateway != 0 ? json(ports.gateway) : json(nullptr);
    } else if (!others.empty() && ChangedProject(tool, arguments, result)) {
        result["same_project_note"] = "同一个工程还开在进程 " + others + " 里，那边看不到这次修改，后保存的会盖掉先保存的。只在一边改。";
    }
    return result;
}

HttpResponse ProjectRouter::Forward(const HttpRequest& request, const Tool& tool, int port, const std::string& target) const {
    using Outcome = local_http::Reply::Outcome;
    constexpr std::chrono::seconds kProbeInterval{5}, kProbeLimit{8};

    std::string headers = std::string(kOriginHeader) + ": " + std::to_string(request.port) + "," +
                          std::to_string(request.remote_port) + "\r\n";
    for (const char* name : {"MCP-Protocol-Version", "Mcp-Method", "Mcp-Name"}) {
        if (const auto value = request.Header(name)) {
            headers.append(name).append(": ").append(*value).append("\r\n");
        }
    }

    // 正常的请求也可能要几十秒，不能按时间放弃。所以隔一会儿问一下它的网络线程还在不在：
    // 只是在编译或者界面卡住的，照样会回答；整个进程不动了的才不会。
    bool frozen = false;
    Clock::time_point next_probe = Clock::now() + kProbeInterval;
    local_http::Reply reply = local_http::Post(port, "/mcp", headers, request.body, [&] {
        if (cancelled_ || Clock::now() < next_probe) {
            return !cancelled_;
        }
        const auto deadline = Clock::now() + kProbeLimit;
        frozen = local_http::Post(port, "/", {}, {}, [&] { return !cancelled_ && Clock::now() < deadline; }).outcome !=
                 Outcome::kReplied;
        next_probe = Clock::now() + kProbeInterval;
        return !frozen && !cancelled_;
    });
    if (reply.outcome == Outcome::kReplied) {
        return {reply.status, std::move(reply.body)};
    }
    if (reply.outcome == Outcome::kNotSent) {
        throw ToolError(target + " 连不上，可能刚刚关闭，没有执行。请用 get_current_eide_info 核对后再试。");
    }
    ThrowLost(tool, cancelled_ ? "转发这次请求的易语言正在关闭或者停止服务。"
                    : frozen   ? target + " 没有响应，可能整个卡住了，请让用户看一下那个易语言。"
                               : target + " 在处理时关闭了，或者停止了服务。");
}
