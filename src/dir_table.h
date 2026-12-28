#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace sfs {

// Whitelisted read-only asset roots under <GameDir>\Data\
// (Excludes SKSE, ShaderCache, Shaders, root Data\*.esp, saves, etc.)
inline constexpr const wchar_t* kAssetRoots[] = {
    L"textures",
    L"meshes",
    L"interface",
    L"music",
    L"sound",
    L"scripts",
    L"grass",
    L"strings"
};

struct CachedEntry {
    DWORD        dwFileAttributes{ 0 };
    FILETIME     ftCreationTime{};
    FILETIME     ftLastAccessTime{};
    FILETIME     ftLastWriteTime{};
    DWORD        nFileSizeHigh{ 0 };
    DWORD        nFileSizeLow{ 0 };
    DWORD        dwReserved0{ 0 };
    std::wstring name;
    std::wstring altName;
    std::wstring nameLower;
};

struct WStrViewHash {
    using is_transparent = void;
    std::size_t operator()(std::wstring_view sv) const noexcept {
        std::uint64_t h = 14695981039346656037ULL;
        for (wchar_t c : sv) {
            h ^= static_cast<std::uint64_t>(c);
            h *= 1099511628211ULL;
        }
        return static_cast<std::size_t>(h);
    }
};

struct WStrViewEqual {
    using is_transparent = void;
    bool operator()(std::wstring_view a, std::wstring_view b) const noexcept {
        return a == b;
    }
};

struct CachedDir {
    std::vector<CachedEntry>                                                     entries;
    std::unordered_map<std::wstring, std::uint32_t, WStrViewHash, WStrViewEqual> indexByLower;
};

struct DirTable {
    std::unordered_map<std::wstring, CachedDir, WStrViewHash, WStrViewEqual> dirs;
    std::uint32_t                                                            totalEntries{ 0 };
};

#pragma pack(push, 1)
struct DiskEntryFixed {
    DWORD         dwFileAttributes;
    FILETIME      ftCreationTime;
    FILETIME      ftLastAccessTime;
    FILETIME      ftLastWriteTime;
    DWORD         nFileSizeHigh;
    DWORD         nFileSizeLow;
    DWORD         dwReserved0;
    std::uint16_t nameLen;
    std::uint16_t altLen;
};
#pragma pack(pop)

} // namespace sfs
