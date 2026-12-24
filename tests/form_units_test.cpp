// 临时创建组件的 units::Host。不需要易语言：用一个假的支持库，它和“扩展界面支持库一”一样，按窗口和组件的编号记着创建过的
// 组件，再用同样的编号创建就当成重新创建，关掉原来的那个。
#include "ide/form_units.h"

#include <cstddef>
#include <map>
#include <utility>
#include <vector>

#include "check.h"

namespace {

using project::units::Host;
using project::units::IsAlive;

struct FakeUnit {  // 组件是 CWnd*，窗口句柄在 0x1C
    std::byte unused[0x1C];
    HWND window;
};
static_assert(offsetof(FakeUnit, window) == 0x1C);

using Id = std::pair<DWORD, DWORD>;
std::map<Id, HWND> g_registry;
std::vector<Id> g_created;

HUNIT WINAPI CreateFake(LPBYTE, INT, DWORD, HWND parent, UINT, HMENU, INT, INT, INT cx, INT cy, DWORD form, DWORD id, HWND, BOOL) {
    g_created.emplace_back(form, id);
    if (const auto old = g_registry.find({form, id}); old != g_registry.end()) {
        PostMessageW(old->second, WM_CLOSE, 0, 0);
    }
    const HWND window = CreateWindowExW(0, L"STATIC", nullptr, WS_CHILD, 0, 0, cx, cy, parent, nullptr, nullptr, nullptr);
    g_registry[{form, id}] = window;
    return reinterpret_cast<HUNIT>(new FakeUnit{{}, window});  // 测试程序很快就退出，不释放
}

PFN_INTERFACE WINAPI GetFake(INT number) {
    return number == ITF_CREATE_UNIT ? reinterpret_cast<PFN_INTERFACE>(CreateFake) : nullptr;
}

void Pump() {
    MSG message;
    while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
        DispatchMessageW(&message);
    }
}

}  // namespace

int main() {
    LIB_DATA_TYPE_INFO type{};
    type.m_pfnGetInterface = GetFake;
    constexpr DWORD kForm = 0x52010001;
    constexpr DWORD kComponent = 0x16010002;

    // 设计器里的活动组件，由 IDE 创建。
    const HWND designer = CreateWindowExW(0, L"STATIC", nullptr, WS_POPUP, 0, 0, 100, 100, nullptr, nullptr, nullptr, nullptr);
    const HUNIT live = CreateFake(nullptr, 0, 0, designer, 0, nullptr, 0, 0, 32, 32, kForm, kComponent, designer, TRUE);
    CHECK(IsAlive(live));

    // 为读属性临时创建几个，不能关掉活动组件，也不能互相关掉。
    g_created.clear();
    {
        Host host;
        const HUNIT first = host.Create(type, {}, kForm, 32, 32);
        const HUNIT second = host.Create(type, {}, kForm, 32, 32);
        Pump();
        CHECK(IsAlive(first) && IsAlive(second));
        CHECK(IsAlive(live));
    }
    Pump();
    CHECK(IsAlive(live));
    CHECK(g_created.size() == 2 && g_created[0].second != g_created[1].second);
    for (const auto& [form, id] : g_created) {
        CHECK(form == kForm);  // 核心库按窗口编号找数据源
        CHECK(HIBYTE(HIWORD(id)) == 0x7F);  // 工程里没有这种编号
    }

    // 说明了编号的照用：选择夹EX 要把里面的组件的编号记进自己的数据。
    g_created.clear();
    {
        Host host;
        host.Create(type, {}, kForm, 32, 32, kComponent + 1);
    }
    CHECK(g_created.size() == 1 && g_created[0].second == kComponent + 1);

    // 用了活动组件的编号，它就没了，记录里的指针还在。
    {
        Host host;
        host.Create(type, {}, kForm, 32, 32, kComponent);
    }
    Pump();
    CHECK(!IsAlive(live));
    CHECK(!IsAlive(0));
    CHECK(!IsAlive(0x10));
    return Failures();
}
