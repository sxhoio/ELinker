#include "ide/gbk.h"

#include <windows.h>

#include "text.h"

namespace {

constexpr UINT kGbk = 936;
constexpr wchar_t kInvalidByte = 0xF700;

// 严格解码，遇到不合法的字节返回 0。
int Decode(const char* gbk, std::size_t size, wchar_t* out, std::size_t capacity) {
    return MultiByteToWideChar(kGbk, MB_ERR_INVALID_CHARS, gbk, static_cast<int>(size), out,
                               static_cast<int>(capacity));
}

}  // namespace

std::string GbkToUtf8(std::string_view gbk) {
    if (gbk.empty()) {
        return {};
    }
    std::wstring wide(gbk.size(), L'\0');  // 一个字节最多解出一个字符
    int length = Decode(gbk.data(), gbk.size(), wide.data(), wide.size());
    if (length == 0) {
        // 有不合法的字节，逐个字符处理。
        for (std::size_t i = 0; i < gbk.size();) {
            const auto byte = static_cast<unsigned char>(gbk[i]);
            wchar_t& out = wide[static_cast<std::size_t>(length++)];
            if (byte < 0x80) {
                out = byte;
                ++i;
            } else if (Decode(&gbk[i], 1, &out, 1) == 1) {
                ++i;
            } else if (i + 1 < gbk.size() && Decode(&gbk[i], 2, &out, 1) == 1) {
                i += 2;
            } else {
                out = static_cast<wchar_t>(kInvalidByte + byte);
                ++i;
            }
        }
    }
    wide.resize(static_cast<std::size_t>(length));
    return ToUtf8(wide);
}

std::optional<std::string> Utf8ToGbk(std::string_view utf8, std::string& bad) {
    const std::wstring wide = FromUtf8(utf8);
    std::string gbk;
    for (std::size_t i = 0; i < wide.size();) {
        const wchar_t c = wide[i];
        if (c < 0x80) {
            gbk += static_cast<char>(c);
            ++i;
            continue;
        }
        if (c >= kInvalidByte + 0x80 && c <= kInvalidByte + 0xFF) {
            gbk += static_cast<char>(c - kInvalidByte);
            ++i;
            continue;
        }
        const int units = IS_HIGH_SURROGATE(c) && i + 1 < wide.size() ? 2 : 1;
        char bytes[4];
        BOOL replaced = FALSE;
        const int size = WideCharToMultiByte(kGbk, WC_NO_BEST_FIT_CHARS, &wide[i], units, bytes, sizeof(bytes), nullptr,
                                             &replaced);
        if (replaced || size == 0) {
            bad = ToUtf8({&wide[i], static_cast<std::size_t>(units)});
            return std::nullopt;
        }
        gbk.append(bytes, static_cast<std::size_t>(size));
        i += static_cast<std::size_t>(units);
    }
    return gbk;
}
