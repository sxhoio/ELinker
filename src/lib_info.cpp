// 支持库入口：IDE 加载 ELinker.fne 后调用 GetNewInf 取得库信息。
#include <epl_sdk.h>

#include "app_data.h"
#include "ide.h"
#include "plugin.h"
#include "quiet_trees.h"
#include "text.h"
#include "version.h"

namespace {

// 库的唯一标识，所有版本都必须相同，不要修改。
char g_guid[] = "01A29CB16094762F9E0A5F794AF1C2CF";
char g_name[] = "ELinker";
char g_empty[] = "";
char g_empty_list[] = "\0";  // 字符串列表以两个 \0 结尾

INT HandleNotify(INT message, DWORD param1) {
    switch (message) {
        case NL_SYS_NOTIFY_FUNCTION:
            ide::SetNotify(reinterpret_cast<PFN_NOTIFY_SYS>(param1));
            quiet_trees::Install();  // 刚载入，IDE 还没有填充支持库树
            return NR_OK;
        case NL_IDE_READY:
            plugin::Start();
            return NR_OK;
        case NL_UNLOAD_FROM_IDE:
            plugin::Stop();
            quiet_trees::Remove();
            // 不能马上卸载：“支持库配置”对话框运行在主窗口的消息处理里，而设置页面显示时
            // 我们子类化了主窗口，返回时还要经过我们的代码。IDE 会等到消息循环空闲时再释放。
            return NR_DELAY_FREE;
        case NL_FREE_LIB_DATA:
            plugin::Stop();
            quiet_trees::Remove();
            return NR_OK;
        case NL_ADD_NEW_ELEMENT:
            return 0;  // SDK 规定 0 表示未处理，由 IDE 照常添加；返回 NR_ERR 没有定义
        default:
            return NR_ERR;  // 未处理
    }
}

// 用户点了“工具”菜单里的功能。我们只有一项。
INT WINAPI RunAddIn(INT) {
    try {
        plugin::OpenSettings();
    } catch (const std::exception& error) {
        Log(L"打开设置页面出错：" + FromUtf8(error.what()));
    }
    return 0;
}

// IDE 通过它通知事件。异常不能穿过这里，否则整个 IDE 会退出。
INT WINAPI OnNotify(INT message, DWORD param1, DWORD) {
    try {
        return HandleNotify(message, param1);
    } catch (const std::exception& error) {
        Log(L"处理 IDE 通知出错：" + FromUtf8(error.what()));
        return NR_ERR;
    }
}

LIB_INFO MakeLibInfo() {
    static std::string explain =
        ToGbk(L"易语言 IDE 插件。不是可视化控件库，不提供命令和数据类型。");
    // 名称和说明，最后是两个空串。IDE 会自动加到“工具”菜单。
    using namespace std::string_view_literals;
    static std::string add_in = ToGbk(L"ELinker 设置\0打开 ELinker 设置页面\0\0"sv);

    LIB_INFO info{};
    info.m_dwLibFormatVer = LIB_FORMAT_VER;
    info.m_szGuid = g_guid;

    info.m_nMajorVersion = kVersionMajor;
    info.m_nMinorVersion = kVersionMinor;
    info.m_nBuildNumber = 2;

    // 面向易语言 5.x；5.95 自带的核心支持库是 5.7。
    info.m_nRqSysMajorVer = 5;
    info.m_nRqSysMinorVer = 0;
    info.m_nRqSysKrnlLibMajorVer = 5;
    info.m_nRqSysKrnlLibMinorVer = 0;

    info.m_szName = g_name;
    info.m_nLanguage = __GBK_LANG_VER;
    info.m_szExplain = explain.data();
    info.m_dwState = _LIB_OS(__OS_WIN) | LBS_IDE_PLUGIN;  // 没有这个标志收不到 IDE 的通知

    // SDK 没有说明这些字段可以为 NULL，不填的给空文本。
    info.m_szAuthor = g_empty;
    info.m_szZipCode = g_empty;
    info.m_szAddress = g_empty;
    info.m_szPhoto = g_empty;
    info.m_szFax = g_empty;
    info.m_szEmail = g_empty;
    info.m_szHomePage = g_empty;
    info.m_szOther = g_empty;
    info.m_szzCategory = g_empty_list;

    info.m_pfnRunAddInFn = RunAddIn;
    info.m_szzAddInFnInfo = add_in.data();
    info.m_pfnNotify = OnNotify;
    // 其余字段保持为 0：没有数据类型、命令和常量。
    return info;
}

}  // namespace

// IDE 按未修饰的名字查找入口，而 stdcall 默认导出成 _GetNewInf@0，所以由 ELinker.def 导出。
// ELinker.def 里不要写中文：link.exe 按 ANSI 读取，UTF-8 注释会吞掉换行。
extern "C" PLIB_INFO WINAPI GetNewInf() {
    static LIB_INFO info = MakeLibInfo();
    return &info;
}
