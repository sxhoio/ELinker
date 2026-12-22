#pragma once

// 插件的生命周期。都在 IDE 主线程调用，Start 和 Stop 可以重复调用。
namespace plugin {

// IDE 就绪。已经初始化过就什么都不做；IDE 会在用户改动支持库配置后重复通知。
void Start();
// 即将被卸载或 IDE 退出：停止服务，移除页签，之后 DLL 可以安全卸载，也可以重新 Start。
void Stop();
// 用户点了“工具”菜单里的“ELinker 设置”。
void OpenSettings();

}  // namespace plugin
