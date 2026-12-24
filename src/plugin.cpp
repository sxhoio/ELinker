#include "plugin.h"

#include "app_data.h"
#include "background.h"
#include "compile/compile.h"
#include "ide.h"
#include "mcp_service.h"
#include "settings_tab.h"
#include "text.h"
#include "tools.h"
#include "updater.h"
#include "version.h"

namespace {

// 按声明的相反顺序销毁：先移除界面，再停服务，取消联网，最后等后台工作做完。
struct Plugin {
    explicit Plugin(HWND ide_window) : Plugin(ide_window, ide::FindWorkBar()) {}
    Plugin(HWND ide_window, HWND work_bar)
        : service(ide_window, background, MakeTools, [] { return !compile::Busy().empty(); }),
          tab(ide_window, work_bar, service, background, updater) {}

    Background background;
    Updater updater;
    McpService service;
    SettingsTab tab;
};

// 用裸指针而不是智能指针：如果 IDE 没有通知就退出，工作线程已经被系统结束，
// 这时由静态析构去停服务会永远等下去。
Plugin* g_plugin = nullptr;

}  // namespace

void plugin::Start() {
    const HWND window = g_plugin ? nullptr : ide::MainWindow();
    if (!window) {
        return;
    }
    g_plugin = new Plugin(window);
    const Config config = LoadConfig();
    // 服务找不到时，靠这一行分清是没有收到就绪通知，还是启动以后出的问题。
    g_plugin->background.Post([allow = config.allow_connections] {
        Log(L"ELinker " + FromUtf8(kVersion) + L" 开始运行，允许 AI 工具连接：" + (allow ? L"开" : L"关"));
    });
    if (config.allow_connections) {
        g_plugin->service.Start();
    }
    g_plugin->updater.Start(config);
    g_plugin->background.Post([] { DeleteReplacedPlugins(PluginPath()); });
}

void plugin::Stop() {
    if (g_plugin && g_plugin->service.busy()) {
        // 编译还在下面的调用栈里，现在销毁会死锁。这只会在编译中途退出 IDE 时发生：
        // 让本模块留在进程里，什么都不释放，等进程结束。
        HMODULE module;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                           reinterpret_cast<LPCWSTR>(&g_plugin), &module);
        return;
    }
    delete g_plugin;
    g_plugin = nullptr;
}

void plugin::OpenSettings() {
    if (g_plugin) {
        g_plugin->tab.Open();
    }
}
