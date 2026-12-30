#include "ide/form_units.h"

#include <detours.h>

#include <algorithm>
#include <cstring>
#include <map>
#include <set>

#include "ide/guard.h"
#include "module.h"

namespace project::units {

using access::LibraryText;

namespace {

constexpr int kFixedProperties = FIXED_WIN_UNIT_PROPERTY_COUNT;
constexpr int kMaxProperties = 500;
constexpr int kLargestValue = 64 << 20;
constexpr std::size_t kWindowHandle = 0x1C;  // 支持库返回的组件是 CWnd*

// 数据源、数据列这几种，lib2.h 只在注释里提到，没有给出宏。值都是文本。
constexpr short kFirstDatabaseText = 1018;
constexpr short kLastDatabaseText = 1022;
constexpr short kDataSourceName = 1018;    // 值是同一个窗口里组件的名称
constexpr short kDataProviderName = 1019;
// lib2.h 里没有的组件类型标志，核心库自己靠它们认出数据源和数据提供者。
constexpr DWORD kIsDataSource = 1 << 18;
constexpr DWORD kIsDataProvider = 1 << 19;

// 以空串结尾的若干个字符串。
std::vector<std::string> Choices(const char* text) {
    std::vector<std::string> choices;
    while (reinterpret_cast<std::uintptr_t>(text) >= 0x10000 && *text && choices.size() < 1000) {
        choices.push_back(LibraryText(text));
        text += std::strlen(text) + 1;
    }
    return choices;
}

PropertyValue Convert(short type, const UNIT_PROPERTY_VALUE& raw) {
    PropertyValue value;
    value.known = true;
    if (IsText(type)) {
        if (raw.m_szText) {
            value.bytes = raw.m_szText;
        }
        return value;
    }
    switch (type) {
        case UD_DOUBLE:
        case UD_DATE_TIME:
            value.real = raw.m_double;
            break;
        case UD_PIC:
        case UD_ICON:
        case UD_CURSOR:
        case UD_MUSIC:
        case UD_FONT:
        case UD_IMAGE_LIST:
        case UD_CUSTOMIZE:
            if (raw.m_data.m_pData && raw.m_data.m_nDataSize > 0 && raw.m_data.m_nDataSize <= kLargestValue) {
                value.bytes.assign(reinterpret_cast<const char*>(raw.m_data.m_pData),
                                   static_cast<std::size_t>(raw.m_data.m_nDataSize));
            }
            break;
        default:
            value.number = raw.m_int;
            break;
    }
    return value;
}

HWND WindowOf(HUNIT unit) {
    return access::Field<HWND>(reinterpret_cast<const void*>(unit), kWindowHandle);
}

// 工程里没有的组件编号。最高字节是 IDE 区分种类用的，组件是 0x16，没有哪一种是 0x7F。
std::uint32_t UnusedId() {
    static std::uint32_t last = 0;
    return 0x7F000000 | (++last & 0xFFFFFF);
}

// ---------------------------------------------------------------- 让 IDE 认得临时组件

std::set<HWND> g_hosted;  // 现在的全部临时组件。组件只在主线程创建，问的也是主线程

using IsComponent = BOOL(__thiscall*)(void* host, HWND window);
IsComponent is_component = reinterpret_cast<IsComponent>(ide_version::Moved(0x475C60));  // NAS_IS_EWIN 的实现，在全部窗口的记录里找活动组件

BOOL __fastcall OnIsComponent(void* host, void*, HWND window) {
    return g_hosted.contains(window) || is_component(host, window);
}

// 核心库创建、销毁和数据有关的组件（表格、数据源、数据提供者……）时，会按窗口编号逐个找窗口里的数据提供者，直接使用记录里的
// 活动组件指针，不检查是不是空的。设计器没有开着这个窗口时都是空的，会在窗口过程里崩溃，guard::Run 拦不住，整个 IDE 退出
// （实测：5.93 自带的核心库，表格绑定数据源、数据源绑定通用提供者）。
bool FollowsData(const LIB_DATA_TYPE_INFO& type) {
    if (type.m_dwState & (kIsDataSource | kIsDataProvider)) {
        return true;
    }
    for (int i = 0; type.m_pPropertyBegin && i < std::min(type.m_nPropertyCount, kMaxProperties); ++i) {
        const short kind = type.m_pPropertyBegin[i].m_shtType;
        if (kind == kDataSourceName || kind == kDataProviderName) {
            return true;
        }
    }
    return false;
}

}  // namespace

bool IsAlive(HUNIT unit) {
    bool alive = false;
    guard::Run([&] { alive = unit && IsWindow(WindowOf(unit)); });
    return alive;
}

bool RecognizeHosted() {
    static bool ready = false;
    constexpr std::string_view kCode("\x51\x53\x55\x8B\x6C\x24\x10\x56\x85\xED\x57\x8B\xF1\x0F\x84", 15);
    if (!ready && std::memcmp(reinterpret_cast<const void*>(is_component), kCode.data(), kCode.size()) == 0) {
        DetourTransactionBegin();
        DetourUpdateThread(GetCurrentThread());
        DetourAttach(reinterpret_cast<void**>(&is_component), reinterpret_cast<void*>(OnIsComponent));
        ready = DetourTransactionCommit() == NO_ERROR;
        if (ready) {
            KeepLoaded();
        }
    }
    return ready;
}

bool IsText(short type) {
    return type == UD_TEXT || type == UD_PICK_TEXT || type == UD_EDIT_PICK_TEXT || type == UD_FILE_NAME ||
           (type >= kFirstDatabaseText && type <= kLastDatabaseText);
}

std::vector<PropertyInfo> Describe(const LIB_DATA_TYPE_INFO& type) {
    std::vector<PropertyInfo> properties;
    for (int i = kFixedProperties; type.m_pPropertyBegin && i < std::min(type.m_nPropertyCount, kMaxProperties); ++i) {
        const UNIT_PROPERTY& property = type.m_pPropertyBegin[i];
        const bool has_choices = property.m_shtType == UD_PICK_INT || property.m_shtType == UD_PICK_TEXT ||
                                 property.m_shtType == UD_EDIT_PICK_TEXT || property.m_shtType == UD_PICK_SPEC_INT;
        properties.push_back({i - kFixedProperties, LibraryText(property.m_szName), property.m_shtType, property.m_wState,
                              has_choices ? Choices(property.m_szzPickStr) : std::vector<std::string>()});
    }
    return properties;
}

std::vector<PropertyValue> ReadValues(const LIB_DATA_TYPE_INFO& type, const std::vector<PropertyInfo>& properties, HUNIT unit) {
    const auto get = Interface<PFN_GET_PROPERTY_DATA>(type, ITF_GET_PROPERTY_DATA);
    std::vector<PropertyValue> values(properties.size());
    for (std::size_t i = 0; get && i < properties.size(); ++i) {
        UNIT_PROPERTY_VALUE raw;
        // 返回的指针归支持库，IDE 也是用完不释放。
        if (!(properties[i].state & UW_ONLY_READ) && get(unit, properties[i].index, &raw)) {
            values[i] = Convert(properties[i].type, raw);
        }
    }
    return values;
}

bool OwnsParent(std::uint32_t type) {
    static std::map<const LIB_DATA_TYPE_INFO*, bool> known;
    const LIB_DATA_TYPE_INFO* const info = HIWORD(type) > 1 ? access::FindComponentType(type) : nullptr;  // 1 是核心支持库
    if (!info) {
        return false;
    }
    const auto [place, added] = known.emplace(info, false);
    if (added) {
        Host host;
        if (host.Create(*info, {}, 0, 32, 32)) {
            place->second = host.DestroysWindow();
        }
    }
    return place->second;
}

bool CoversWindow(std::uint32_t type) {
    const LIB_DATA_TYPE_INFO* const info = HIWORD(type) > 1 ? access::FindComponentType(type) : nullptr;
    return info && LibraryText(info->m_szName) == "\xB4\xB0\xBF\xDA" "EX";  // GBK 的“窗口EX”
}

Host::~Host() {
    for (; !made_.empty(); made_.pop_back()) {
        g_hosted.erase(made_.back());
        DestroyWindow(made_.back());
    }
    if (IsWindow(window_)) {  // 最后一个扩展界面的组件销毁时，会顺便销毁父窗口
        DestroyWindow(window_);
    }
}

HUNIT Host::Create(const LIB_DATA_TYPE_INFO& type, std::string_view data, std::uint32_t form, int width, int height,
                   std::uint32_t id) {
    const auto create = Interface<PFN_CREATE_UNIT>(type, ITF_CREATE_UNIT);
    if (!window_) {
        window_ = CreateWindowExW(0, L"STATIC", nullptr, WS_POPUP, 0, 0, 800, 600, nullptr, nullptr, nullptr, nullptr);
    }
    if (!window_ || !create) {
        return 0;
    }
    if (form != 0 && FollowsData(type)) {
        const void* const object = access::FindForm({PageType::kForm, form});
        if (!object || !access::DesignerOpen(object)) {
            form = 0;  // 找不到窗口它就不再往下找
        }
    }
    // 支持库不会修改这份数据，参数只是没写 const。
    auto* const bytes = data.empty() ? nullptr : reinterpret_cast<LPBYTE>(const_cast<char*>(data.data()));
    next_id_ += 50;  // 和 IDE 一样每个组件留出一段控件编号
    const HUNIT unit = create(bytes, static_cast<INT>(data.size()), 0, window_, next_id_, nullptr, 0, 0, width, height, form,
                              id ? id : UnusedId(), window_, TRUE);
    if (unit) {
        made_.push_back(WindowOf(unit));
        g_hosted.insert(made_.back());
    }
    return unit;
}

void Host::Nest(HUNIT unit, HUNIT container) {
    SetParent(WindowOf(unit), WindowOf(container));
}

void Host::Settle(HUNIT unit) {
    SendMessageA(WindowOf(unit), 0x806F, 0, 0);  // IDE 创建组件以后都发这两个
    SendMessageA(WindowOf(unit), 0x8076, 0, 0);
}

bool Host::DestroysWindow() {
    g_hosted.erase(made_.back());
    DestroyWindow(made_.back());
    made_.pop_back();
    return !IsWindow(window_);
}

}  // namespace project::units
