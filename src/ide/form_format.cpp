#include "ide/form_format.h"

#include <algorithm>
#include <cstring>

namespace form_format {
namespace {

// 顺序读取，越界以后一直失败。
class Reader {
public:
    explicit Reader(std::string_view data) : data_(data) {}

    std::uint32_t Number() {
        std::uint32_t value = 0;
        const std::string_view bytes = Bytes(sizeof(value));
        if (ok_) {
            std::memcpy(&value, bytes.data(), sizeof(value));
        }
        return value;
    }
    int Int() { return static_cast<int>(Number()); }
    std::string_view Bytes(std::size_t size) {
        if (!ok_ || size > data_.size()) {
            ok_ = false;
            return {};
        }
        const std::string_view bytes = data_.substr(0, size);
        data_.remove_prefix(size);
        return bytes;
    }
    std::string_view Text() {
        const std::size_t end = data_.find('\0');
        if (end == std::string_view::npos) {
            ok_ = false;
            return {};
        }
        const std::string_view text = Bytes(end);
        Bytes(1);
        return text;
    }
    // 个数，后面每一项占 size 字节。
    std::uint32_t Count(std::size_t size) {
        const std::uint32_t count = Number();
        ok_ = ok_ && count <= data_.size() / size;
        return ok_ ? count : 0;
    }
    std::string_view Rest() { return Bytes(data_.size()); }
    bool ok() const { return ok_; }
    bool empty() const { return data_.empty(); }

private:
    std::string_view data_;
    bool ok_ = true;
};

constexpr std::size_t kReserved = 20;

void Append(std::string& out, std::uint32_t value) {
    out.append(reinterpret_cast<const char*>(&value), sizeof(value));
}

}  // namespace

bool Parse(std::string_view record, Item& item) {
    Reader reader(record);
    item = {};
    item.type = reader.Number();
    reader.Bytes(kReserved);
    item.name = reader.Text();
    item.comment = reader.Text();
    if (item.is_menu()) {
        item.hot_key = reader.Number();
        item.level = reader.Int();
        item.state = reader.Number();
        item.title = reader.Text();
        reader.Bytes(kReserved);  // 前 4 字节是处理子程序，源程序里总是 0，按子程序名称推导
        return reader.ok() && reader.empty();
    }
    item.live = reader.Number();
    item.left = reader.Int();
    item.top = reader.Int();
    item.width = reader.Int();
    item.height = reader.Int();
    reader.Number();
    item.parent = reader.Number();
    item.children.resize(reader.Count(sizeof(std::uint32_t)));
    for (std::uint32_t& child : item.children) {
        child = reader.Number();
    }
    item.cursor = reader.Bytes(reader.Count(1));
    item.tag = reader.Text();
    reader.Number();
    item.state = reader.Number();
    item.tab_index = reader.Int();
    reader.Bytes(reader.Count(2 * sizeof(std::uint32_t)) * 2 * sizeof(std::uint32_t));  // 事件，同上
    reader.Bytes(kReserved);
    item.data = reader.Rest();
    return reader.ok();
}

std::string Build(const Item& item, std::string_view original) {
    constexpr std::size_t kHead = sizeof(std::uint32_t) + kReserved;
    std::string out(original.substr(0, kHead));
    out.resize(kHead);
    std::memcpy(out.data(), &item.type, sizeof(item.type));
    out.append(item.name).append(1, '\0').append(item.comment).append(1, '\0');
    if (item.is_menu()) {
        Append(out, item.hot_key);
        Append(out, static_cast<std::uint32_t>(item.level));
        Append(out, item.state);
        out.append(item.title).append(1, '\0');
        return original.empty() ? out.append(kReserved, '\0') : out.append(original.substr(original.size() - kReserved));
    }
    Append(out, 0);  // 活动组件
    for (const int value : {item.left, item.top, item.width, item.height}) {
        Append(out, static_cast<std::uint32_t>(value));
    }
    Append(out, 0);
    Append(out, item.parent);
    Append(out, static_cast<std::uint32_t>(item.children.size()));
    for (const std::uint32_t child : item.children) {
        Append(out, child);
    }
    Append(out, static_cast<std::uint32_t>(item.cursor.size()));
    out.append(item.cursor).append(item.tag).append(1, '\0');
    Append(out, 0);
    Append(out, item.state);
    Append(out, static_cast<std::uint32_t>(item.tab_index));
    Append(out, 0);  // 事件，源程序里总是没有
    out.append(kReserved, '\0').append(item.data);
    return out;
}

std::string WithoutLive(std::string_view record) {
    std::string copy(record);
    Item item;
    if (Parse(record, item) && !item.is_menu()) {
        constexpr std::uint32_t kNone = 0;
        const std::size_t at = sizeof(std::uint32_t) + kReserved + item.name.size() + 1 + item.comment.size() + 1;
        std::memcpy(copy.data() + at, &kNone, sizeof(kNone));
    }
    return copy;
}

int TabOf(const Item& tab_control, std::uint32_t child) {
    const auto found = std::ranges::find(tab_control.children, child);
    return child == 0 || found == tab_control.children.end()
               ? -1
               : static_cast<int>(std::count(tab_control.children.begin(), found, 0u));
}

}  // namespace form_format
