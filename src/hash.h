#pragma once

#include <windows.h>
#include <bcrypt.h>

#include <string>
#include <string_view>

// 分几次送入数据，算出 SHA-256。用系统自带的实现，可以在任意线程使用。
class Sha256Hash {
public:
    Sha256Hash();
    ~Sha256Hash();
    Sha256Hash(const Sha256Hash&) = delete;
    Sha256Hash& operator=(const Sha256Hash&) = delete;

    void Add(std::string_view data);
    // 64 个小写的十六进制数字，系统出错时返回空。只能调用一次，之后不能再 Add。
    std::string Finish();

private:
    BCRYPT_HASH_HANDLE hash_ = nullptr;
    bool ok_;
};
