// 窗口工具里不需要 IDE 的部分：窗口写成文本、解析操作和文本、四个工具的结果。数据都是手写的。
#include <windows.h>
#include <commctrl.h>
#include <epl_sdk.h>

#include <clocale>
#include <cstring>

#include "arguments.h"
#include "check.h"
#include "form_tool.h"
#include "ide/gbk.h"
#include "ide/workspace.h"

using nlohmann::json;

namespace {

std::string Gbk(const std::string& utf8) {
    std::string bad;
    return *Utf8ToGbk(utf8, bad);
}

// ---------------------------------------------------------------- 手写的窗口

constexpr std::uint32_t kButton = 0x10004, kGroup = 0x10005, kTabs = 0x10006, kTimer = 0x10007, kLabel = 0x10008;

struct Builder {
    forms::View view;

    Builder() {
        view.data.name = Gbk("启动窗口");
        view.data.assembly = Gbk("窗口程序集_启动窗口");
        view.hash = "h1";
        Type(form_format::kWindowType, "窗口");
        Type(kButton, "按钮");
        Type(kGroup, "分组框", true);
        Type(kTabs, "选择夹", false, true);
        Type(kTimer, "时钟", false, false, true);
        Type(kLabel, "标签");
        Kind(form_format::kWindowType, {{"标题", UD_TEXT}, {"底色", UD_COLOR_BACK}});
        Kind(kButton, {{"标题", UD_TEXT}, {"类型", UD_PICK_INT, {"通常", "默认 按钮"}}, {"字体", UD_FONT}, {"可视", UD_BOOL}});
        Kind(kGroup, {{"标题", UD_TEXT}});
        Kind(kTabs, {{"子夹管理", UD_CUSTOMIZE}});
        Kind(kLabel, {{"标题", UD_TEXT}, {"图片", UD_PIC}, {"皮肤", UD_CUSTOMIZE}});
        Kind(kTimer, {{"时钟周期", UD_INT}});
        Add(form_format::kWindowType, "", 0, {50, 50, 725, 467});
        Set(0, 0, Text("示例"));
    }

    void Type(std::uint32_t type, const char* name, bool container = false, bool tabs = false, bool invisible = false) {
        view.data.types[type] = {Gbk(name), Gbk("系统核心支持库"), container, tabs, invisible};
    }
    struct P {
        const char* name;
        short type;
        std::vector<const char*> choices = {};
    };
    void Kind(std::uint32_t type, std::vector<P> properties) {
        project::ComponentKind kind{type, {}, {}};
        int index = 0;
        for (const P& p : properties) {
            std::vector<std::string> choices;
            for (const char* choice : p.choices) choices.push_back(Gbk(choice));
            kind.properties.push_back({index++, Gbk(p.name), p.type, 0, choices});
            project::PropertyValue value;
            value.known = true;
            if (p.type == UD_BOOL) value.number = 1;
            if (p.type == UD_COLOR_BACK) value.number = static_cast<int>(CLR_DEFAULT);
            if (p.type == UD_FONT) value.bytes = Font("宋体", 9, false);
            kind.defaults.push_back(value);
        }
        view.properties.kinds.push_back(std::move(kind));
    }
    static project::PropertyValue Text(const std::string& utf8) {
        project::PropertyValue value;
        value.known = true;
        value.bytes = Gbk(utf8);
        return value;
    }
    static project::PropertyValue Number(int number) {
        project::PropertyValue value;
        value.known = true;
        value.number = number;
        return value;
    }
    static std::string Font(const char* face, int points, bool bold) {
        LOGFONTA font{};
        font.lfHeight = -MulDiv(points, 96, 72);
        font.lfWeight = bold ? FW_BOLD : FW_NORMAL;
        const std::string name = Gbk(face);
        std::memcpy(font.lfFaceName, name.c_str(), name.size() + 1);
        return {reinterpret_cast<const char*>(&font), sizeof(font)};
    }
    static std::string List(const std::vector<std::string>& items) {
        std::string bytes(2, '\0');
        bytes[0] = static_cast<char>(items.size());
        for (const std::string& item : items) {
            const std::string gbk = Gbk(item);
            const auto size = static_cast<std::uint32_t>(gbk.size());
            bytes.append(reinterpret_cast<const char*>(&size), 4).append(gbk);
        }
        return bytes;
    }

    // 返回组件在 components 里的位置。parent 是位置，0 表示窗口。
    std::size_t Add(std::uint32_t type, const std::string& name, std::size_t parent, forms::Rect rect, int tab = -1) {
        project::FormItem item;
        item.id = 100 + static_cast<std::uint32_t>(view.form.components.size());
        item.type = type;
        item.name = Gbk(name);
        item.left = rect.left;
        item.top = rect.top;
        item.width = rect.width;
        item.height = rect.height;
        item.state = form_format::kVisible | form_format::kTabStop;
        item.tab = tab;
        if (parent) {
            project::FormItem& above = view.form.components[parent];
            item.parent = above.id;
            above.children.push_back(item.id);
        }
        view.form.components.push_back(item);
        const auto kind = std::ranges::find(view.properties.kinds, type, &project::ComponentKind::type);
        if (kind != view.properties.kinds.end()) {
            view.properties.components.push_back({item.id, kind->defaults});
        }
        return view.form.components.size() - 1;
    }
    // 上面按显示的先后加；记录和子组件表里是反过来的，靠前的在上层。
    Builder& TopFirst() {
        auto& all = view.form.components;
        std::reverse(all.begin() + 1, all.end());
        for (project::FormItem& item : all) {
            for (auto tab = item.children.begin(); tab != item.children.end();) {
                const auto end = std::find(tab, item.children.end(), 0u);
                std::reverse(tab, end);
                tab = end == item.children.end() ? end : end + 1;
            }
        }
        return *this;
    }
    void EndTab(std::size_t tabs) { view.form.components[tabs].children.push_back(0); }
    void Set(std::size_t component, std::size_t property, project::PropertyValue value) {
        const std::uint32_t id = view.form.components[component].id;
        std::ranges::find(view.properties.components, id, &project::ComponentProperties::id)->values[property] = value;
    }
    void Bind(std::size_t component, const char* event) {
        view.data.bindings.push_back({view.form.components[component].id, 0, Gbk(event), Gbk("子程序")});
    }
    void Menu(const std::string& name, const std::string& title, int level, std::uint32_t state = 0, std::uint32_t key = 0) {
        project::FormItem item;
        item.id = 900 + static_cast<std::uint32_t>(view.form.menus.size());
        item.type = form_format::kMenuType;
        item.name = Gbk(name);
        item.title = Gbk(title);
        item.level = level;
        item.state = state;
        item.hot_key = key;
        view.form.menus.push_back(item);
    }
};

Builder Sample() {
    Builder b;
    b.Bind(0, "创建完毕");
    b.Menu("文件菜单", "文件(&F)", 0);
    b.Menu("退出菜单", "退出 \"现在\"", 1, form_format::kMenuDisabled, 7);
    b.view.data.bindings.push_back({901, 0, "", Gbk("子程序")});
    const auto group = b.Add(kGroup, "分组框1", 0, {16, 216, 112, 88});
    const auto ok = b.Add(kButton, "按钮2", group, {16, 24, 80, 48});
    b.Set(ok, 0, Builder::Text("确定"));
    b.Set(ok, 1, Builder::Number(1));
    b.Set(ok, 2, [] { auto v = Builder::Number(0); v.bytes = Builder::Font("宋体", 10, true); return v; }());
    b.Set(ok, 3, Builder::Number(0));
    b.Bind(ok, "被单击");
    const auto tabs = b.Add(kTabs, "选择夹1", 0, {296, 200, 232, 80});
    const auto first = b.Add(kLabel, "标签3", tabs, {16, 32, 48, 24}, 0);
    b.Set(first, 0, Builder::Text("说明\r\n第二行\\"));
    b.EndTab(tabs);
    const auto second = b.Add(kLabel, "标签4", tabs, {1, 2, 3, 4}, 1);
    b.Set(second, 1, [] { auto v = Builder::Number(0); v.bytes = "12345"; return v; }());
    b.Set(second, 2, [] { auto v = Builder::Number(0); v.bytes = "skin"; return v; }());
    b.EndTab(tabs);
    project::PropertyValue list = Builder::Number(0);
    list.bytes = Builder::List({"夹1", "夹2"});
    b.Set(tabs, 0, list);
    const auto quit = b.Add(kButton, "按钮1", 0, {208, 88, 72, 40});
    b.Set(quit, 0, Builder::Text("退出"));
    b.view.form.components[quit].state |= form_format::kDisabled;
    b.view.form.components[quit].tag = Gbk("标记 1");
    b.Add(kTimer, "时钟1", 0, {0, 0, 32, 32});
    return b.TopFirst();
}

FormApi Api() {
    FormApi api;
    api.hot_key = [](std::uint32_t) { return std::string("Ctrl+Q"); };
    api.events = [](const forms::View&, std::uint32_t type) {
        if (type == form_format::kMenuType) return std::vector<FormEvent>{{"被选择", "", ""}};
        return type == kButton ? std::vector<FormEvent>{{"被单击", "", ""}, {"按下某键", "键代码: 整数型", "逻辑型"}}
                               : std::vector<FormEvent>();
    };
    return api;
}

std::string Error(const std::function<void()>& work) {
    try {
        work();
    } catch (const ToolError& error) {
        std::printf("     %s\n", error.what());
        return error.what();
    }
    return {};
}

bool Has(const std::string& text, const char* part) {
    return text.find(part) != std::string::npos;
}

// ---------------------------------------------------------------- 读

void TestRender() {
    const Builder b = Sample();
    const auto page = form_text::Render(b.view, {}, Api());
    std::printf("%s\n", page.text.c_str());
    CHECK(page.text ==
          "窗口 启动窗口 50,50,725,467 标题=\"示例\" 事件:创建完毕\n"
          "  菜单\n"
          "    文件菜单 \"文件(&F)\"\n"
          "      退出菜单 \"退出 \\\"现在\\\"\" 快捷键=Ctrl+Q 禁止=真 事件:被选择\n"
          "  分组框 分组框1 16,216,112,88\n"
          "    按钮 按钮2 16,24,80,48 标题=\"确定\" 类型=\"默认 按钮\" 字体=\"宋体, 10, 粗体\" 可视@3=假 事件:被单击\n"
          "  选择夹 选择夹1 296,200,232,80 子夹管理=[\"夹1\", \"夹2\"]\n"
          "    [子夹 1 \"夹1\"]\n"
          "      标签 标签3 16,32,48,24 标题=\"说明\\r\\n第二行\\\\\"\n"
          "    [子夹 2 \"夹2\"]\n"
          "      标签 标签4 1,2,3,4 图片=（5字节）\n"
          "  按钮 按钮1 208,88,72,40 标记=\"标记 1\" 禁止=真 标题=\"退出\"\n"
          "  时钟 时钟1 0,0,32,32\n");
    CHECK(page.total == 7 && !page.next_offset && page.detail == form_text::Detail::kNormal);

    form_text::Options only;
    only.components = {"按钮2"};
    const auto one = form_text::Render(b.view, only, Api());
    std::printf("%s\n", one.text.c_str());
    CHECK(one.detail == form_text::Detail::kFull && one.total == 1);
    CHECK(Has(one.text, "窗口 启动窗口（续）\n  分组框 分组框1（续）\n    按钮 按钮2 "));
    CHECK(Has(one.text, "可视=真 禁止=假 可停留焦点=真 锁定=假 停留顺序=0"));
    CHECK(Has(one.text, "可绑定: 被单击(), 按下某键(键代码: 整数型)→逻辑型"));
    CHECK(!Has(one.text, "按钮1 "));

    // 事件只列一次，参数也只写一次
    form_text::Options full;
    full.detail = form_text::Detail::kFull;
    const auto all = form_text::Render(b.view, full, Api());
    CHECK(Has(all.text, "可绑定: 被单击(), 按下某键(键代码: 整数型)→逻辑型") && Has(all.text, "可绑定: 同按钮2"));
    CHECK(Has(all.text, "窗口 启动窗口 50,50,725,467 备注=\"\" 标记=\"\" 可视=真 禁止=假 鼠标指针=0 标题="));  // 窗口没有焦点和锁定

    // 默认的鼠标指针和默认就不停留焦点的不写
    Builder usual = Sample();
    usual.view.data.types[kLabel].tab_stop = false;
    for (project::FormItem& item : usual.view.form.components) {
        item.cursor.assign(4, '\0');
        if (item.type == kLabel || item.type == form_format::kWindowType) item.state &= ~form_format::kTabStop;
    }
    CHECK(form_text::Render(usual.view, {}, Api()).text == page.text);
    auto font = Builder::Number(0);  // 14 像素是 10.5 磅，写成 11 的话写回去就大了一个像素
    font.bytes = Builder::Font("宋体", 10, false);
    const LONG height = -14;
    std::memcpy(font.bytes.data(), &height, sizeof(height));
    Builder sized = Sample();
    for (std::size_t i = 0; i < sized.view.form.components.size(); ++i) {
        if (sized.view.form.components[i].type == kButton) sized.Set(i, 2, font);
    }
    CHECK(Has(form_text::Render(sized.view, {}, Api()).text, "字体=\"宋体, 10.5\""));

    usual.view.form.components[1].cursor[0] = 2;
    usual.view.form.components[2].cursor = "很长的光标文件";
    const auto cursors = form_text::Render(usual.view, {}, Api());
    CHECK(Has(cursors.text, " 鼠标指针=2") && Has(cursors.text, " 鼠标指针=（21字节）"));

    only.components = {"选择夹1", "退出菜单"};
    only.depth = 1;
    only.detail = form_text::Detail::kOutline;
    const auto inside = form_text::Render(b.view, only, Api());
    CHECK(inside.total == 3 && Has(inside.text, "标签4") && Has(inside.text, "退出菜单") && !Has(inside.text, "文件菜单"));

    // 菜单能绑定的事件：没有下级、不是分隔条的才有。指名时每个都写，不指名时只写一次。
    Builder menus = Sample();
    menus.Menu("分隔条1", "-", 1);
    menus.Menu("更多菜单", "更多", 1);
    menus.Menu("关于菜单", "关于", 2);
    form_text::Options named;
    named.components = {"文件菜单", "退出菜单", "分隔条1", "更多菜单", "关于菜单"};
    const auto listed = form_text::Render(menus.view, named, Api());
    std::printf("%s\n", listed.text.c_str());
    CHECK(listed.total == 0);
    CHECK(Has(listed.text, "    文件菜单 \"文件(&F)\"\n"
                           "      退出菜单 \"退出 \\\"现在\\\"\" 快捷键=Ctrl+Q 禁止=真 事件:被选择\n"
                           "        可绑定: 被选择()\n"
                           "      分隔条1 \"-\"\n"
                           "      更多菜单 \"更多\"\n"
                           "        关于菜单 \"关于\"\n"
                           "          可绑定: 被选择()\n"));
    form_text::Options whole;
    whole.detail = form_text::Detail::kFull;
    const std::string once = form_text::Render(menus.view, whole, Api()).text;
    CHECK(once.find("可绑定: 被选择()") != once.npos && once.find("可绑定: 被选择()") == once.rfind("可绑定: 被选择()"));
    CHECK(!Has(form_text::Render(menus.view, {}, Api()).text, "可绑定"));
    // 读到的文本写回去，“可绑定”行不算菜单。
    const std::string menu_text = listed.text.substr(listed.text.find("  菜单\n"));
    const std::vector<forms::Menu> again = form_text::ParseMenu(menu_text);
    CHECK(again.size() == 5 && again[2].name == "分隔条1" && again[4].name == "关于菜单" && again[4].level == 2);
    const form_text::Parsed full_text = form_text::Parse(once, "新窗口");
    const auto* full_menus = [&]() -> const forms::SetMenus* {
        for (const forms::Edit& edit : full_text.edits) {
            if (const auto* found = std::get_if<forms::SetMenus>(&edit)) return found;
        }
        return nullptr;
    }();
    CHECK(full_menus && full_menus->menus.size() == 5);

    form_text::Options shallow;
    shallow.depth = 1;
    const auto top = form_text::Render(b.view, shallow, Api());
    CHECK(top.total == 4 && Has(top.text, "分组框1 16,216,112,88 （含 1 个子组件）") && !Has(top.text, "按钮2"));

    form_text::Options outline;
    outline.detail = form_text::Detail::kOutline;
    const auto brief = form_text::Render(b.view, outline, Api());
    CHECK(Has(brief.text, "按钮 按钮2 16,24,80,48 标题=\"确定\" 事件:被单击\n") && !Has(brief.text, "字体"));

    CHECK(Has(Error([&] { form_text::Render(b.view, {{"没有"}}, Api()); }), "没有这些组件"));

    Builder broken = Sample();
    broken.view.properties.unreadable.push_back(broken.view.form.components[2].id);
    broken.view.data.types.erase(kTimer);
    const auto bad = form_text::Render(broken.view, {}, Api());
    CHECK(Has(bad.text, "（属性读不到）") && Has(bad.text, "未知组件 时钟1"));
}

Builder Big(int count) {
    Builder b;
    std::size_t group = 0;
    for (int i = 1; i < count; ++i) {
        if (i % 40 == 1) {
            group = b.Add(kGroup, "分组框" + std::to_string(i), 0, {10, 10, 300, 200});
        } else {
            const auto button = b.Add(kButton, "按钮" + std::to_string(i), group, {100, 200, 80, 32});
            b.Set(button, 0, Builder::Text("功能按钮" + std::to_string(i)));
            // 真实的窗口里，不少组件还改过字体和类型。
            if (i % 2 == 0) {
                auto font = Builder::Number(0);
                font.bytes = Builder::Font("微软雅黑", 10, false);
                b.Set(button, 2, font);
                b.Set(button, 1, Builder::Number(1));
            }
            if (i % 3 == 0) b.Bind(button, "被单击");
        }
    }
    b.Add(kLabel, "末尾", 0, {1, 1, 1, 1});
    return b.TopFirst();
}

void TestBatches() {
    const Builder b = Big(400);
    const auto first = form_text::Render(b.view, {}, Api());
    CHECK(first.detail == form_text::Detail::kOutline && first.total == 400 && first.next_offset == 200);
    form_text::Options rest;
    rest.offset = 180;
    const auto second = form_text::Render(b.view, rest, Api());
    CHECK(second.next_offset == 380 && Has(second.text, "窗口 启动窗口（续）\n  分组框 分组框161（续）\n    按钮 按钮181 "));
    CHECK(!Has(first.text, "分组框201 ") && Has(first.text, "按钮200 "));
    rest.offset = 1000;
    CHECK(form_text::Render(b.view, rest, Api()).text == "窗口 启动窗口（续）\n");

    // 字符数。25 个组件和 400 个组件。
    const Builder little = Big(25);
    std::printf("     25 个组件：默认 %zu 字节\n", form_text::Render(little.view, {}, Api()).text.size());
    form_text::Options all;
    all.limit = 1000;
    all.detail = form_text::Detail::kOutline;
    const std::string outline = form_text::Render(b.view, all, Api()).text;
    all.detail = form_text::Detail::kNormal;
    const std::string normal = form_text::Render(b.view, all, Api()).text;
    const auto characters = [](const std::string& text) {
        return std::ranges::count_if(text, [](char c) { return (c & 0xC0) != 0x80; });
    };
    std::printf("     字符：25 个组件 %lld；400 个组件概要 %lld，默认属性 %lld，默认第一批 %lld\n",
                static_cast<long long>(characters(form_text::Render(little.view, {}, Api()).text)),
                static_cast<long long>(characters(outline)), static_cast<long long>(characters(normal)),
                static_cast<long long>(characters(first.text)));
}

// ---------------------------------------------------------------- 只读要显示的

// 只留下 ids 的属性，和真正只读这几个得到的一样。
forms::View Only(const forms::View& full, const std::vector<std::uint32_t>& ids) {
    forms::View view = full;
    const auto unwanted = [&](std::uint32_t id) { return std::ranges::find(ids, id) == ids.end(); };
    std::erase_if(view.properties.components, [&](const project::ComponentProperties& each) { return unwanted(each.id); });
    std::erase_if(view.properties.unreadable, unwanted);
    return view;
}

std::vector<std::string> Names(const forms::View& view, const std::vector<std::uint32_t>& ids) {
    std::vector<std::string> names;
    for (const project::FormItem& item : view.form.components) {
        if (std::ranges::find(ids, item.id) != ids.end()) {
            names.push_back(&item == &view.form.components.front() ? "窗口" : GbkToUtf8(item.name));
        }
    }
    std::ranges::sort(names);
    return names;
}

void TestNeeded() {
    const Builder sample = Sample();
    const auto needs = [&](const form_text::Options& options, std::vector<std::string> expected) {
        const auto ids = form_text::Needed(sample.view, options);
        std::ranges::sort(expected);
        CHECK(Names(sample.view, ids) == expected);
        CHECK(form_text::Render(Only(sample.view, ids), options, Api()).text ==
              form_text::Render(sample.view, options, Api()).text);
    };
    const std::vector<std::string> everything = {"窗口",  "分组框1", "按钮2", "选择夹1",
                                                 "标签3", "标签4",   "按钮1", "时钟1"};
    needs({}, everything);
    form_text::Options options;
    options.limit = 2;
    needs(options, {"窗口", "分组框1", "按钮2"});
    options.offset = 1;  // 分组框只是带一笔（续），不用读
    needs(options, {"按钮2", "选择夹1"});
    options.offset = 3;  // 选择夹只是带一笔，但子夹标题要读它
    needs(options, {"选择夹1", "标签3", "标签4"});
    options.offset = 100;
    needs(options, {});
    options = {};
    options.depth = 1;
    needs(options, {"窗口", "分组框1", "选择夹1", "按钮1", "时钟1"});
    options = {};
    options.components = {"按钮2"};
    needs(options, {"按钮2"});
    options.components = {"标签4", "启动窗口"};
    needs(options, {"窗口", "选择夹1", "标签4"});
    options.components = {"退出菜单"};
    needs(options, {});
    options.components = {"分组框1"};
    options.depth = 1;
    needs(options, {"分组框1", "按钮2"});
    for (const auto detail : {form_text::Detail::kOutline, form_text::Detail::kNormal, form_text::Detail::kFull}) {
        options = {};
        options.detail = detail;
        needs(options, everything);
        options.offset = 3;
        options.limit = 2;
        needs(options, {"选择夹1", "标签3", "标签4"});
    }
    CHECK(Has(Error([&] { form_text::Needed(sample.view, {{"没有"}}); }), "没有这些组件"));

    // 读不到的标记照样带出来；大窗口翻页
    Builder broken = Sample();
    broken.view.properties.unreadable.push_back(broken.view.form.components[2].id);
    CHECK(form_text::Render(Only(broken.view, form_text::Needed(broken.view, {})), {}, Api()).text ==
          form_text::Render(broken.view, {}, Api()).text);
    const Builder big = Big(400);
    for (const int offset : {0, 180, 200, 399, 1000}) {
        form_text::Options page;
        page.offset = offset;
        const auto ids = form_text::Needed(big.view, page);
        CHECK(ids.size() <= 201);
        CHECK(form_text::Render(Only(big.view, ids), page, Api()).text == form_text::Render(big.view, page, Api()).text);
    }
}

// ---------------------------------------------------------------- 操作

template <class T>
const T* Get(const std::vector<forms::Edit>& edits, std::size_t i) {
    return i < edits.size() ? std::get_if<T>(&edits[i]) : nullptr;
}

void TestEdits() {
    const auto edits = form_edit::Parse(json::parse(R"([
        {"op":"set","component":"按钮1","properties":{"标题":"登录","左边":20,"可视":false,"字体":"宋体, 9"},"copy_from":"按钮2","copy":["字体"]},
        {"op":"set","component":"按钮1","rect":[1,2,3,4]},
        {"op":"add","type":"编辑框","name":"账号框","rect":[16,24,120,24],"parent":"选择夹1","tab":2,"properties":{"内容":"a"}},
        {"op":"add","like":"时钟1","rect":[1,2]},
        {"op":"delete","component":"标签1"},
        {"op":"move","component":"按钮1","parent":"","above":"按钮2"},
        {"op":"rename","component":"按钮1","new_name":"登录按钮"},
        {"op":"bind","component":"登录按钮","event":"被单击"},
        {"op":"unbind","component":"登录按钮","event":"被单击","new_name":"旧处理"},
        {"op":"menu","text":"  菜单\n    文件 \"文件\"\n      退出 \"退出\" 快捷键=Ctrl+Q 可视=假 禁止=真 选中=真 原名=关闭 事件:被选择"},
        {"op":"menu","text":""}
    ])"));
    CHECK(edits.size() == 11);
    const auto* set = Get<forms::SetProperties>(edits, 0);
    CHECK(set && set->component == "按钮1" && set->properties.size() == 4 && set->copy_from == "按钮2" &&
          set->copy == std::vector<std::string>{"字体"});
    const auto* rect = Get<forms::SetProperties>(edits, 1);
    CHECK(rect && rect->properties.size() == 4 && std::get<double>(rect->properties[2].second) == 3);
    const auto* add = Get<forms::AddComponent>(edits, 2);
    CHECK(add && add->tab == 2 && add->parent == "选择夹1" && add->rect.width == 120 && add->properties.size() == 1);
    const auto* like = Get<forms::AddComponent>(edits, 3);
    CHECK(like && like->type.empty() && like->like == "时钟1" && like->rect.width == 0);
    const auto* move = Get<forms::MoveComponent>(edits, 5);
    CHECK(move && move->parent && move->parent->empty() && move->above == "按钮2" && !move->tab);
    const auto* menu = Get<forms::SetMenus>(edits, 9);
    CHECK(menu && menu->menus.size() == 2 && menu->menus[1].level == 1 && menu->menus[1].hot_key == "Ctrl+Q" &&
          !menu->menus[1].visible && !menu->menus[1].enabled && menu->menus[1].checked && menu->menus[1].old_name == "关闭");
    CHECK(Get<forms::SetMenus>(edits, 10) && Get<forms::SetMenus>(edits, 10)->menus.empty());

    const struct {
        const char* edits;
        const char* says;
    } wrong[] = {
        {R"([])", "非空数组"},
        {R"([1])", "第 1 个操作"},
        {R"([{"component":"a"}])", "带 op"},
        {R"([{"op":"delete","component":"a"},{"op":"remove","component":"a"}])", "第 2 个操作的 op"},
        {R"([{"op":"set","name":"a","properties":{}}])", "的 name"},
        {R"([{"op":"set","properties":{"标题":"a"}}])", "的 component：缺少"},
        {R"([{"op":"set","component":"a"}])", "没有要改的内容"},
        {R"([{"op":"set","component":"a","props":{"标题":"a"}}])", "的 props"},
        {R"([{"op":"set","component":"a","properties":["标题"]}])", "写成对象"},
        {R"([{"op":"set","component":"a","properties":{"左边":"20"}}])", "properties.左边"},
        {R"([{"op":"set","component":"a","properties":{"左边":1.5}}])", "整数"},
        {R"([{"op":"set","component":"a","properties":{"可视":1}}])", "true 或 false"},
        {R"([{"op":"set","component":"a","properties":{"名称":"b"}}])", "rename"},
        {R"([{"op":"set","component":"a","properties":{"图片":"（5字节）"}}])", "占位"},
        {R"([{"op":"set","component":"a","properties":{"标题":null}}])", "值只能是"},
        {R"([{"op":"set","component":"a","rect":[1,2]}])", "的 rect"},
        {R"([{"op":"set","component":"a","rect":[1,2,3,4],"properties":{"左边":1}}])", "重复"},
        {R"([{"op":"set","component":"a","copy":["字体"]}])", "copy_from"},
        {R"([{"op":"add","rect":[1,2,3,4]}])", "的 type"},
        {R"([{"op":"add","type":"按钮"}])", "缺少位置"},
        {R"([{"op":"add","type":"按钮","rect":"1,2,3,4"}])", "[左边,顶边,宽度,高度]"},
        {R"([{"op":"add","type":"按钮","rect":[1,2,-3,4]}])", "rect[2]"},
        {R"([{"op":"add","type":"按钮","rect":[1,2,3,4],"tab":0}])", "的 tab"},
        {R"([{"op":"move","component":"a"}])", "至少一个"},
        {R"([{"op":"move","component":"a","to_top":true,"above":"b"}])", "只能给一个"},
        {R"([{"op":"move","component":"a","rect":[1,2,3,4]}])", "的 rect"},
        {R"([{"op":"rename","component":"a"}])", "new_name"},
        {R"([{"op":"menu"}])", "缺少整个菜单"},
        {R"([{"op":"menu","text":"a \"1\"\n    b \"2\""}])", "跳级"},
        {R"([{"op":"menu","text":"a 标题"}])", "菜单写成"},
        {R"([{"op":"menu","text":"a \"1\" 颜色=红"}])", "没有属性"},
        {R"([{"op":"menu","text":"a \"1\" 快捷键=#7"}])", "Ctrl+S"},
    };
    for (const auto& each : wrong) {
        CHECK(Has(Error([&] { form_edit::Parse(json::parse(each.edits)); }), each.says));
    }
}

// ---------------------------------------------------------------- 文本

void TestText() {
    // 读出来的文本直接解析回来，属性名和值要一样。
    const Builder b = Sample();
    const std::string text = form_text::Render(b.view, {}, Api()).text;
    const form_text::Parsed parsed = form_text::Parse(text, "新窗口");
    CHECK(parsed.width == 725 && parsed.height == 467 && parsed.lines.size() == parsed.edits.size());
    const auto* window = Get<forms::SetProperties>(parsed.edits, 0);
    CHECK(window && window->properties.size() == 3 && window->properties[0].first == "左边" &&
          std::get<double>(window->properties[1].second) == 50);
    CHECK(parsed.skipped == std::vector<std::string>{"标签4.图片"});
    std::vector<const forms::AddComponent*> adds;
    std::size_t binds = 0;
    const forms::SetMenus* menus = nullptr;
    for (const forms::Edit& edit : parsed.edits) {
        if (const auto* add = std::get_if<forms::AddComponent>(&edit)) adds.push_back(add);
        if (const auto* menu = std::get_if<forms::SetMenus>(&edit)) menus = menu;
        binds += std::holds_alternative<forms::BindEvent>(edit);
    }
    CHECK(adds.size() == 7 && binds == 3 && menus && menus->menus.size() == 2);
    CHECK(menus && menus->menus[1].title == "退出 \"现在\"" && !menus->menus[1].enabled);
    if (adds.size() == 7) {
        CHECK(adds[1]->name == "按钮2" && adds[1]->parent == "分组框1" && adds[1]->tab == 0);
        CHECK(adds[1]->properties.size() == 4 && std::get<std::string>(adds[1]->properties[2].second) == "宋体, 10, 粗体" &&
              adds[1]->properties[3].first == "可视@3" && !std::get<bool>(adds[1]->properties[3].second));
        CHECK(std::get<std::vector<std::string>>(adds[2]->properties[0].second) == (std::vector<std::string>{"夹1", "夹2"}));
        CHECK(adds[3]->parent == "选择夹1" && adds[3]->tab == 1 &&
              std::get<std::string>(adds[3]->properties[0].second) == "说明\r\n第二行\\");
        CHECK(adds[4]->tab == 2 && adds[4]->parent == "选择夹1");
        CHECK(adds[5]->parent.empty() && std::get<std::string>(adds[5]->properties[0].second) == "标记 1");
    }
    // 详细视图也能解析（“可绑定”行跳过）。
    form_text::Options full;
    full.detail = form_text::Detail::kFull;
    CHECK(form_text::Parse(form_text::Render(b.view, full, Api()).text, "新窗口").edits.size() >= 11);
    CHECK(form_text::Parse("", "a").edits.empty());

    // 小数点总是“.”，和进程的区域设置无关。不是小数的都当成文本。
    std::setlocale(LC_ALL, "de-DE");
    const auto numbers = form_text::Parse("按钮 甲 1,2,3,4 a=-0.5 b=1e3 c=12 d=0x10 e=inf f=1,5 g=- h=nan i=1.5x", "a");
    std::setlocale(LC_ALL, "C");
    const auto* parts = Get<forms::AddComponent>(numbers.edits, 0);
    CHECK(parts && parts->properties.size() == 9 && std::get<double>(parts->properties[0].second) == -0.5 &&
          std::get<double>(parts->properties[1].second) == 1000 && std::get<double>(parts->properties[2].second) == 12);
    for (std::size_t i = 3; parts && i < parts->properties.size(); ++i) {
        CHECK(std::holds_alternative<std::string>(parts->properties[i].second));
    }
    CHECK(form_text::Parse("按钮 甲 1,2,3,4\n  按钮 乙 1,2,3,4\n", "a").edits.size() == 2);

    const struct {
        const char* text;
        const char* says;
    } wrong[] = {
        {"窗口 a 1,2,3\n", "第 1 行"},
        {"按钮 甲\n", "左边,顶边"},
        {"按钮 甲 1,2,3,4 标题\n", "属性=值"},
        {"按钮 甲 1,2,3,4 标题=\"a\n", "引号"},
        {"按钮 甲 1,2,3,4 项目=[a]\n", "列表"},
        {"[子夹 1]\n", "子夹行"},
        {"按钮 甲（续）\n", "不完整"},
        {"分组框 甲 1,2,3,4 （含 2 个子组件）\n", "不完整"},
        {"\t按钮 甲 1,2,3,4\n", "空格"},
        {"菜单\n", ""},
    };
    for (const auto& each : wrong) {
        CHECK(Has(Error([&] { form_text::Parse(each.text, "a"); }), each.says));
    }
}

// ---------------------------------------------------------------- 工具

void TestTools() {
    const Builder b = Sample();
    std::vector<forms::Edit> received;
    forms::NewForm added;
    bool conflict = false, read_fails = false, refuse = false;
    FormApi api = Api();
    std::vector<std::uint32_t> asked;
    api.read = [&](const std::string&, const ChooseComponents& choose) {
        if (read_fails) throw Workspace::Problem("读不了");
        asked = choose(b.view);
        return Only(b.view, asked);
    };
    api.edit = [&](const std::string& form, const std::string&, const std::vector<forms::Edit>& edits, bool dry_run) {
        if (conflict) throw Workspace::Conflict("按钮1 被改过", {"", "", "h9", 0, 0}, false);
        received = edits;
        forms::Written written;
        written.form = form;
        written.hash = dry_run ? "" : "h2";
        written.components = {{"按钮1", false}};
        written.new_subs = {"_按钮1_被单击"};
        written.renamed = {{"a", "b", true, 2}};
        return written;
    };
    api.add = [&](const forms::NewForm& form) {
        if (refuse) throw Workspace::Problem("第 2 项：不行");
        added = form;
        forms::Written written;
        written.form = form.name;
        return written;
    };
    api.remove = [](const std::string& form, const std::string&) {
        forms::Written written;
        written.form = form;
        return written;
    };
    const std::vector<Tool> tools = MakeFormTools(api);
    CHECK(tools.size() == 4 && tools[0].read_only && !tools[1].read_only && tools[3].destructive);
    const auto call = [&](int i, const char* arguments) {
        const json value = json::parse(arguments);
        const std::string problem = CheckArguments(tools[static_cast<std::size_t>(i)].input_schema, value);
        if (!problem.empty()) throw ToolError(problem);
        return tools[static_cast<std::size_t>(i)].call(19300, value);
    };
    const json read = call(0, R"({"form":"启动窗口"})");
    CHECK(read["form_hash"] == "h1" && read["total"] == 7 && read["assembly"] == "窗口程序集_启动窗口" &&
          !read.contains("next_offset"));
    const json part = call(0, R"({"form":"启动窗口","limit":2,"offset":1})");
    CHECK(part["next_offset"] == 3);
    CHECK((Names(b.view, asked) == std::vector<std::string>{"按钮2", "选择夹1"}));

    const char* edit = R"({"form":"启动窗口","form_hash":"h1","edits":[{"op":"set","component":"按钮1","properties":{"标题":"a"}}]})";
    const json edited = call(1, edit);
    CHECK(received.size() == 1 && edited["form_hash"] == "h2" && edited["new_subs"][0] == "_按钮1_被单击" &&
          edited["renamed"][0]["references"] == 2 && Has(edited["changed"], "按钮 按钮1 208,88,72,40"));
    read_fails = true;
    CHECK(call(1, edit)["changed_names"][0] == "按钮1");  // 写成功后读不出来不能报失败
    read_fails = false;
    const json dry = call(1, R"({"form":"启动窗口","form_hash":"h1","dry_run":true,"edits":[{"op":"delete","component":"按钮1"}]})");
    CHECK(dry["dry_run"] == true && !dry.contains("form_hash") && !dry.contains("changed"));
    conflict = true;
    try {
        call(1, edit);
        CHECK(false);
    } catch (const ToolError& error) {
        std::printf("     %s\n", error.what());
        CHECK(error.content["form_hash"] == "h9");
    }
    CHECK(Has(Error([&] { call(1, R"({"form":"a","edits":[{}]})"); }), "form_hash"));

    const json form = call(2, R"({"name":"新窗口","text":"窗口 x 0,0,300,200 标题=\"t\"\n  标签 甲 1,2,3,4 图片=（5字节）"})");
    CHECK(added.name == "新窗口" && added.width == 300 && added.edits.size() == 2 && form["skipped"][0] == "甲.图片");
    refuse = true;  // 说的是 text 的第几行，不是第几项
    CHECK(Has(Error([&] { call(2, R"({"name":"新窗口","text":"窗口 x 0,0,300,200\n\n  标签 甲 1,2,3,4"})"); }), "text 第 3 行：不行"));
    refuse = false;
    call(2, R"({"name":"副本","like":"启动窗口"})");
    CHECK(added.like == "启动窗口" && added.edits.empty());
    CHECK(call(3, R"({"form":"a","form_hash":"h"})")["deleted"] == true);

    std::size_t length = 0;
    for (const Tool& tool : tools) length += tool.description.size() + tool.input_schema.dump().size();
    std::printf("     四个工具的说明和参数共 %zu 字节\n", length);
}

// 嵌套对象：写了 properties 就逐层检查，没写就放行。
void TestNestedArguments() {
    const json inner = {{"type", "object"}, {"properties", {{"name", {{"type", "string"}}}}}, {"required", {"name"}}};
    const json schema = {{"type", "object"}, {"properties", {{"item", inner}, {"free", {{"type", "object"}}}}}};
    CHECK(CheckArguments(schema, {{"item", {{"name", "a"}}}, {"free", {{"any", 1}}}}).empty());
    CHECK(CheckArguments(schema, {{"item", {{"name", 1}}}}).find("item.name") != std::string::npos);
    CHECK(CheckArguments(schema, {{"item", {{"name", "a"}, {"x", 1}}}}).find("item.x") != std::string::npos);
    CHECK(CheckArguments(schema, {{"item", json::object()}}).find("item.name") != std::string::npos);
    CHECK(!CheckArguments(schema, {{"free", 1}}).empty());
}

}  // namespace

int main() {
    SetConsoleOutputCP(CP_UTF8);
    std::setvbuf(stdout, nullptr, _IONBF, 0);  // 崩溃时也能看到卡在哪
    try {
        TestRender();
        TestBatches();
        TestNeeded();
        TestEdits();
        TestText();
        TestTools();
    } catch (const std::exception& error) {
        std::printf("FAIL 没有接住的异常：%s\n", error.what());
        ++g_failures;
    }
    TestNestedArguments();
    return Failures();
}
