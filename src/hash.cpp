#include "hash.h"

namespace {

// 现成的句柄 BCRYPT_SHA256_ALG_HANDLE 和一步算完的 BCryptHash 都是 Windows 10 才有，这里用 Windows 7 也有的写法。
// 打开一次以后一直留着，每次都重新打开太慢。
BCRYPT_ALG_HANDLE Algorithm() {
    static const BCRYPT_ALG_HANDLE algorithm = [] {
        BCRYPT_ALG_HANDLE handle = nullptr;
        return BCryptOpenAlgorithmProvider(&handle, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0 ? handle : nullptr;
    }();
    return algorithm;
}

}  // namespace

Sha256Hash::Sha256Hash() : ok_(BCryptCreateHash(Algorithm(), &hash_, nullptr, 0, nullptr, 0, 0) == 0) {}

Sha256Hash::~Sha256Hash() {
    if (hash_) {
        BCryptDestroyHash(hash_);
    }
}

void Sha256Hash::Add(std::string_view data) {
    ok_ = ok_ && BCryptHashData(hash_, reinterpret_cast<PUCHAR>(const_cast<char*>(data.data())),
                                static_cast<ULONG>(data.size()), 0) == 0;
}

std::string Sha256Hash::Finish() {
    unsigned char digest[32];
    std::string hex;
    if (ok_ && BCryptFinishHash(hash_, digest, sizeof(digest), 0) == 0) {
        for (const unsigned char byte : digest) {
            constexpr char kDigits[] = "0123456789abcdef";
            hex += kDigits[byte >> 4];
            hex += kDigits[byte & 15];
        }
    }
    return hex;
}
