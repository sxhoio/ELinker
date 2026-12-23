#include "external_tool.h"

#include "arguments.h"
#include "external_code.h"
#include "ide_info.h"
#include "text.h"
#include "tool_support.h"

using nlohmann::json;

Tool MakeExternalTool(MainThread& main_thread, HANDLE cancel) {
    return {"open_external_code", "查看别的工程或模块的代码",
            "把磁盘上的一个易语言源文件（.e）或易模块（.ec）解包成文本，用来参考旧工程、看模块里的代码。"
            "返回结果目录和代码文件清单，接着用你自己的读文件、搜索工具去看。只读，不影响当前工程，不需要打开工程。"
            "文件没变时直接用上次的结果；只保留最近 5 份。一次只能解一个，最多 60 秒。"
            "需要用户装了 e-packager，没装时返回安装办法。",
            [&main_thread, cancel](int, const json& arguments) {
                external_code::Options options;
                options.root = external_code::DefaultRoot();
                const std::wstring exe = IdePath();
                options.ide_dir = exe.substr(0, exe.find_last_of(L'\\'));
                options.cancel = cancel;
                json result = external_code::Open(FromUtf8(arguments.at("file_path").get<std::string>()), options);
                // 工程路径只是让 AI 知道连的是哪个 IDE，取不到（例如正在编译）不影响结果。
                json project_path;
                try {
                    project_path = ProjectPathOf(main_thread);
                } catch (const std::exception&) {
                }
                result["project_path"] = std::move(project_path);
                return result;
            },
            ParseJson(R"({"type":"object","properties":{"file_path":{"type":"string","description":".e 或 .ec 文件的完整路径"}},)"
                      R"("required":["file_path"],"additionalProperties":false})")};
}
