#pragma once

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

namespace sfs {

struct Hash128 {
    std::uint64_t hi{ 0 };
    std::uint64_t lo{ 0 };

    bool operator==(const Hash128& o) const noexcept { return hi == o.hi && lo == o.lo; }
    bool operator!=(const Hash128& o) const noexcept { return !(*this == o); }
    bool IsZero() const noexcept { return hi == 0 && lo == 0; }

    std::string ToHex() const {
        char buf[33]{};
        std::snprintf(buf, sizeof(buf), "%016llx%016llx",
                      static_cast<unsigned long long>(hi),
                      static_cast<unsigned long long>(lo));
        return std::string(buf, 32);
    }

    std::wstring ToWHex() const {
        wchar_t buf[33]{};
        std::swprintf(buf, 33, L"%016llx%016llx",
                      static_cast<unsigned long long>(hi),
                      static_cast<unsigned long long>(lo));
        return std::wstring(buf, 32);
    }
};

// Dual independent 64-bit streaming hasher (FNV-1a + Murmur/SplitMix avalanche)
class Hasher128 {
public:
    Hasher128() noexcept
        : h1_(0xcbf29ce484222325ULL),
          h2_(0x9e3779b97f4a7c15ULL) {}

    void Update(const void* data, std::size_t len) noexcept {
        if (!data || len == 0) return;
        const auto* p = static_cast<const std::uint8_t*>(data);
        std::uint64_t a = h1_;
        std::uint64_t b = h2_;

        std::size_t i = 0;
        while (i + 8 <= len) {
            std::uint64_t chunk = 0;
            std::memcpy(&chunk, p + i, 8);
            // Lane 1
            a ^= chunk;
            a *= 0x100000001b3ULL;
            a = (a << 27) | (a >> 37);
            // Lane 2
            std::uint64_t k = chunk * 0xbf58476d1ce4e5b9ULL;
            k ^= (k >> 31);
            k *= 0x94d049bb133111ebULL;
            b ^= k;
            b = ((b << 31) | (b >> 33)) * 5ULL + 0x52dce729ULL;
            i += 8;
        }
        while (i < len) {
            const std::uint64_t byteVal = p[i++];
            a ^= byteVal;
            a *= 0x100000001b3ULL;
            b ^= (byteVal + 0x9e3779b97f4a7c15ULL + (b << 6) + (b >> 2));
            b *= 0x94d049bb133111ebULL;
        }
        h1_ = a;
        h2_ = b;
    }

    template <typename T>
    void UpdatePod(const T& v) noexcept {
        Update(&v, sizeof(T));
    }

    void UpdateSep(std::uint8_t tag = 0xFF) noexcept {
        Update(&tag, 1);
    }

    void UpdateStr(const char* s) noexcept {
        if (s) {
            Update(s, std::strlen(s));
        }
        UpdateSep(0x00);
    }

    void UpdateWStr(const std::wstring& s) noexcept {
        if (!s.empty()) {
            Update(s.data(), s.size() * sizeof(wchar_t));
        }
        UpdateSep(0x01);
    }

    Hash128 Final() const noexcept {
        std::uint64_t a = h1_;
        std::uint64_t b = h2_;
        a ^= a >> 33;
        a *= 0xff51afd7ed558ccdULL;
        a ^= a >> 33;
        a *= 0xc4ceb9fe1a85ec53ULL;
        a ^= a >> 33;

        b ^= b >> 30;
        b *= 0xbf58476d1ce4e5b9ULL;
        b ^= b >> 27;
        b *= 0x94d049bb133111ebULL;
        b ^= b >> 31;
        return Hash128{ a, b };
    }

private:
    std::uint64_t h1_;
    std::uint64_t h2_;
};

} // namespace sfs
