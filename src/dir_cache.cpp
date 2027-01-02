#include "dir_cache.h"
#include "common.h"
#include "dir_table.h"

#include <MinHook.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <memory>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace sfs {

namespace {

constexpr std::uint32_t kDirCacheMagic     = 0x43444653u; // 'SFDC'
constexpr std::uint32_t kDirCacheVersion   = 2u;
constexpr std::size_t   kMaxVirtualHandles = 8192;

// Virtual handle slot allocated in a private VirtualAlloc pool (O(1) lock-free IsVirtualHandle check)
struct VirtualFindState {
    std::shared_ptr<const DirTable> tableRef;
    const CachedDir*                dir{ nullptr };
    std::wstring                    patternLower;
    bool                            matchAll{ false };
    bool                            dirsOnly{ false };
    std::size_t                     nextIdx{ 0 };
    bool                            inUse{ false };
    std::uint32_t                   nextFree{ 0 };
};

struct ActiveRecordState {
    std::wstring             relDir;
    std::vector<CachedEntry> entries;
    bool                     reachedEnd{ false };
};

// Function pointer typedefs
using FnFindFirstFileExW     = HANDLE(WINAPI*)(LPCWSTR, FINDEX_INFO_LEVELS, LPVOID, FINDEX_SEARCH_OPS, LPVOID, DWORD);
using FnFindFirstFileW       = HANDLE(WINAPI*)(LPCWSTR, LPWIN32_FIND_DATAW);
using FnFindNextFileW        = BOOL(WINAPI*)(HANDLE, LPWIN32_FIND_DATAW);
using FnFindFirstFileExA     = HANDLE(WINAPI*)(LPCSTR, FINDEX_INFO_LEVELS, LPVOID, FINDEX_SEARCH_OPS, LPVOID, DWORD);
using FnFindFirstFileA       = HANDLE(WINAPI*)(LPCSTR, LPWIN32_FIND_DATAA);
using FnFindNextFileA        = BOOL(WINAPI*)(HANDLE, LPWIN32_FIND_DATAA);
using FnFindClose            = BOOL(WINAPI*)(HANDLE);
using FnGetFileAttributesW   = DWORD(WINAPI*)(LPCWSTR);
using FnGetFileAttributesExW = BOOL(WINAPI*)(LPCWSTR, GET_FILEEX_INFO_LEVELS, LPVOID);
using FnGetFileAttributesA   = DWORD(WINAPI*)(LPCSTR);
using FnGetFileAttributesExA = BOOL(WINAPI*)(LPCSTR, GET_FILEEX_INFO_LEVELS, LPVOID);

FnFindFirstFileExW     oFindFirstFileExW     = nullptr;
FnFindFirstFileW       oFindFirstFileW       = nullptr;
FnFindNextFileW        oFindNextFileW        = nullptr;
FnFindFirstFileExA     oFindFirstFileExA     = nullptr;
FnFindFirstFileA       oFindFirstFileA       = nullptr;
FnFindNextFileA        oFindNextFileA        = nullptr;
FnFindClose            oFindClose            = nullptr;
FnGetFileAttributesW   oGetFileAttributesW   = nullptr;
FnGetFileAttributesExW oGetFileAttributesExW = nullptr;
FnGetFileAttributesA   oGetFileAttributesA   = nullptr;
FnGetFileAttributesExA oGetFileAttributesExA = nullptr;

// Global state
std::atomic<bool> g_active{ false };
bool              g_replayMode{ false }; // true = loaded frozen cache from disk; false = passive record mode
bool              g_dirty{ false };
Hash128           g_envFingerprint{};
std::wstring      g_dirCacheFilePath;

// Replay table (immutable once loaded, released at DeactivateDirCache)
SRWLOCK                         g_frozenLock = SRWLOCK_INIT;
std::shared_ptr<const DirTable> g_frozenTable;

// Passive record table (populated on 1st launch; also serves OAR on 1st launch!)
SRWLOCK                                        g_recLock = SRWLOCK_INIT;
std::shared_ptr<DirTable>                      g_recTable;
SRWLOCK                                        g_activeRecLock = SRWLOCK_INIT;
std::unordered_map<HANDLE, ActiveRecordState>  g_activeRecords;

// Virtual handle pool
VirtualFindState* g_poolBase{ nullptr };
std::uintptr_t    g_poolStart{ 0 };
std::uintptr_t    g_poolEnd{ 0 };
SRWLOCK           g_poolLock = SRWLOCK_INIT;
std::uint32_t     g_poolFreeHead{ 0 };
constexpr std::uint32_t kNoFreeSlot = 0xFFFFFFFFu;

// Stats
std::atomic<std::uint64_t> g_findHits{ 0 };
std::atomic<std::uint64_t> g_findMisses{ 0 };
std::atomic<std::uint64_t> g_attrHits{ 0 };
std::atomic<std::uint64_t> g_attrMisses{ 0 };
std::uint64_t              g_loadMs{ 0 };
std::uint64_t              g_saveMs{ 0 };
bool                       g_savedToDisk{ false };

thread_local bool t_inHook = false;

struct ReentrancyGuard {
    bool prev;
    ReentrancyGuard() noexcept : prev(t_inHook) { t_inHook = true; }
    ~ReentrancyGuard() noexcept { t_inHook = prev; }
};

inline UINT FileApiCodePage() noexcept {
    return AreFileApisANSI() ? CP_ACP : CP_OEMCP;
}

std::wstring AnsiToWideFile(LPCSTR s) {
    if (!s || !*s) return {};
    const UINT cp = FileApiCodePage();
    int n = MultiByteToWideChar(cp, 0, s, -1, nullptr, 0);
    if (n <= 1) return {};
    std::wstring out(static_cast<std::size_t>(n - 1), L'\0');
    MultiByteToWideChar(cp, 0, s, -1, out.data(), n - 1);
    return out;
}

// Fast zero-allocation ASCII path widening; falls back to heap AnsiToWideFile on non-ASCII or long paths.
LPCWSTR AnsiToWideStack(LPCSTR s, wchar_t* buf, std::size_t cap, std::wstring& heapFallback) {
    if (!s || !*s) return L"";
    std::size_t i = 0;
    while (s[i] != '\0') {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c >= 0x80 || i + 1 >= cap) {
            heapFallback = AnsiToWideFile(s);
            return heapFallback.c_str();
        }
        buf[i] = static_cast<wchar_t>(c);
        ++i;
    }
    buf[i] = L'\0';
    return buf;
}

void FindDataWToA(const WIN32_FIND_DATAW& w, WIN32_FIND_DATAA& a) noexcept {
    std::memset(&a, 0, sizeof(a));
    a.dwFileAttributes = w.dwFileAttributes;
    a.ftCreationTime   = w.ftCreationTime;
    a.ftLastAccessTime = w.ftLastAccessTime;
    a.ftLastWriteTime  = w.ftLastWriteTime;
    a.nFileSizeHigh    = w.nFileSizeHigh;
    a.nFileSizeLow     = w.nFileSizeLow;
    a.dwReserved0      = w.dwReserved0;
    a.dwReserved1      = w.dwReserved1;
    const UINT cp = FileApiCodePage();
    WideCharToMultiByte(cp, 0, w.cFileName, -1, a.cFileName, MAX_PATH, nullptr, nullptr);
    a.cFileName[MAX_PATH - 1] = '\0';
    WideCharToMultiByte(cp, 0, w.cAlternateFileName, -1, a.cAlternateFileName, 14, nullptr, nullptr);
    a.cAlternateFileName[13] = '\0';
}

void FindDataAToW(const WIN32_FIND_DATAA& a, WIN32_FIND_DATAW& w) noexcept {
    std::memset(&w, 0, sizeof(w));
    w.dwFileAttributes = a.dwFileAttributes;
    w.ftCreationTime   = a.ftCreationTime;
    w.ftLastAccessTime = a.ftLastAccessTime;
    w.ftLastWriteTime  = a.ftLastWriteTime;
    w.nFileSizeHigh    = a.nFileSizeHigh;
    w.nFileSizeLow     = a.nFileSizeLow;
    w.dwReserved0      = a.dwReserved0;
    w.dwReserved1      = a.dwReserved1;
    const UINT cp = FileApiCodePage();
    MultiByteToWideChar(cp, 0, a.cFileName, -1, w.cFileName, MAX_PATH);
    w.cFileName[MAX_PATH - 1] = L'\0';
    MultiByteToWideChar(cp, 0, a.cAlternateFileName, -1, w.cAlternateFileName, 14);
    w.cAlternateFileName[13] = L'\0';
}

bool InitHandlePool() {
    if (g_poolBase) return true;
    const std::size_t bytes = kMaxVirtualHandles * sizeof(VirtualFindState);
    void* mem = VirtualAlloc(nullptr, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!mem) return false;
    g_poolBase  = static_cast<VirtualFindState*>(mem);
    g_poolStart = reinterpret_cast<std::uintptr_t>(mem);
    g_poolEnd   = g_poolStart + bytes;
    for (std::uint32_t i = 0; i < kMaxVirtualHandles; ++i) {
        new (&g_poolBase[i]) VirtualFindState();
        g_poolBase[i].nextFree = (i + 1 < kMaxVirtualHandles) ? (i + 1) : kNoFreeSlot;
    }
    g_poolFreeHead = 0;
    return true;
}

inline bool IsVirtualHandle(HANDLE h) noexcept {
    const auto p = reinterpret_cast<std::uintptr_t>(h);
    return g_poolStart != 0 && p >= g_poolStart && p < g_poolEnd &&
           ((p - g_poolStart) % sizeof(VirtualFindState)) == 0;
}

VirtualFindState* AllocVirtualHandle() noexcept {
    AcquireSRWLockExclusive(&g_poolLock);
    if (g_poolFreeHead == kNoFreeSlot) {
        ReleaseSRWLockExclusive(&g_poolLock);
        return nullptr;
    }
    const std::uint32_t idx = g_poolFreeHead;
    VirtualFindState* slot = &g_poolBase[idx];
    g_poolFreeHead = slot->nextFree;
    slot->inUse = true;
    ReleaseSRWLockExclusive(&g_poolLock);
    return slot;
}

void FreeVirtualHandle(VirtualFindState* slot) noexcept {
    if (!slot) return;
    slot->tableRef.reset();
    slot->dir = nullptr;
    slot->patternLower.clear();
    slot->inUse = false;
    const std::uint32_t idx = static_cast<std::uint32_t>(slot - g_poolBase);
    AcquireSRWLockExclusive(&g_poolLock);
    slot->nextFree = g_poolFreeHead;
    g_poolFreeHead = idx;
    ReleaseSRWLockExclusive(&g_poolLock);
}

bool NormalizePathToStack(LPCWSTR raw, wchar_t* buf, std::size_t cap, std::size_t& outLen) noexcept {
    if (!raw || !*raw || cap < 2) return false;
    const wchar_t* p = raw;
    if ((p[0] == L'\\' && p[1] == L'\\' && p[2] == L'?' && p[3] == L'\\') ||
        (p[0] == L'\\' && p[1] == L'?' && p[2] == L'?' && p[3] == L'\\')) {
        p += 4;
    }
    std::size_t len = 0;
    bool prevSlash = false;
    for (; *p != L'\0'; ++p) {
        wchar_t c = (*p == L'/') ? L'\\' : *p;
        if (c == L'\\') {
            if (prevSlash && len > 0) continue;
            prevSlash = true;
        } else {
            prevSlash = false;
            c = FastLowerW(c);
        }
        if (len + 1 >= cap) return false;
        buf[len++] = c;
    }
    if (len == 0) return false;
    buf[len] = L'\0';
    outLen = len;
    return true;
}

bool IsWhitelistedAssetRootView(std::wstring_view relPath) noexcept {
    if (relPath.empty()) return false;
    const std::size_t slash = relPath.find(L'\\');
    const std::size_t rootLen = (slash == std::wstring_view::npos) ? relPath.size() : slash;
    for (const wchar_t* r : kAssetRoots) {
        if (std::wcslen(r) == rootLen && std::wmemcmp(relPath.data(), r, rootLen) == 0) {
            return true;
        }
    }
    return false;
}

// Returns: 1 = extracted into outRel (zero alloc), 0 = outside whitelisted Data roots, -1 = buffer overflow (use heap fallback)
int ExtractRelAssetPathView(LPCWSTR rawPath, wchar_t* normBuf, std::size_t normCap, std::wstring_view& outRel) noexcept {
    if (!rawPath || !*rawPath) return 0;
    std::size_t len = 0;
    if (!NormalizePathToStack(rawPath, normBuf, normCap, len)) {
        return (*rawPath == L'\0') ? 0 : -1;
    }

    std::wstring_view norm(normBuf, len);
    while (norm.size() >= 2 && norm[0] == L'.' && norm[1] == L'\\') {
        norm.remove_prefix(2);
    }
    while (!norm.empty() && norm.back() == L'\\') {
        norm.remove_suffix(1);
    }
    if (norm.empty()) return 0;

    if (norm.find(L"\\..\\") != std::wstring_view::npos ||
        (norm.size() >= 3 && norm.substr(norm.size() - 3) == L"\\..") ||
        (norm.size() >= 3 && norm.substr(0, 3) == L"..\\")) {
        return 0;
    }

    if (norm.size() > g_dataDirLower.size() &&
        norm.substr(0, g_dataDirLower.size()) == g_dataDirLower) {
        outRel = norm.substr(g_dataDirLower.size());
    } else if (norm.size() > 5 && norm.substr(0, 5) == L"data\\") {
        wchar_t cwdBuf[MAX_PATH]{};
        DWORD n = GetCurrentDirectoryW(MAX_PATH, cwdBuf);
        if (n == 0 || n >= MAX_PATH) return 0;
        wchar_t cwdNorm[MAX_PATH + 2]{};
        std::size_t cwdLen = 0;
        if (!NormalizePathToStack(cwdBuf, cwdNorm, MAX_PATH + 1, cwdLen)) return 0;
        if (cwdNorm[cwdLen - 1] != L'\\') {
            cwdNorm[cwdLen++] = L'\\';
            cwdNorm[cwdLen] = L'\0';
        }
        std::wstring_view cwdView(cwdNorm, cwdLen);
        if (cwdView != g_gameDirLower) return 0;
        outRel = norm.substr(5);
    } else {
        return 0;
    }

    return IsWhitelistedAssetRootView(outRel) ? 1 : 0;
}

bool IsWhitelistedAssetRoot(const std::wstring& relPath) noexcept {
    return IsWhitelistedAssetRootView(relPath);
}

bool ExtractRelAssetPath(LPCWSTR rawPath, std::wstring& outRel) {
    if (!rawPath || !*rawPath) return false;
    std::wstring norm = ToLowerNormalizePath(rawPath);
    if (norm.empty()) return false;

    while (norm.size() >= 2 && norm[0] == L'.' && norm[1] == L'\\') {
        norm.erase(0, 2);
    }
    while (!norm.empty() && norm.back() == L'\\') {
        norm.pop_back();
    }

    if (norm.find(L"\\..\\") != std::wstring::npos ||
        (norm.size() >= 3 && norm.compare(norm.size() - 3, 3, L"\\..") == 0) ||
        (norm.size() >= 3 && norm.compare(0, 3, L"..\\") == 0)) {
        return false;
    }

    if (norm.size() > g_dataDirLower.size() &&
        norm.compare(0, g_dataDirLower.size(), g_dataDirLower) == 0) {
        outRel = norm.substr(g_dataDirLower.size());
    } else if (norm.size() > 5 && norm.compare(0, 5, L"data\\") == 0) {
        wchar_t cwdBuf[MAX_PATH]{};
        DWORD n = GetCurrentDirectoryW(MAX_PATH, cwdBuf);
        if (n == 0 || n >= MAX_PATH) return false;
        std::wstring cwdLower = ToLowerNormalizePath(cwdBuf);
        if (!cwdLower.empty() && cwdLower.back() != L'\\') cwdLower.push_back(L'\\');
        if (cwdLower + L"data\\" != g_dataDirLower) return false;
        outRel = norm.substr(5);
    } else {
        return false;
    }

    return IsWhitelistedAssetRoot(outRel);
}

void FillWin32FindData(const CachedEntry& e, WIN32_FIND_DATAW& out) noexcept {
    std::memset(&out, 0, sizeof(out));
    out.dwFileAttributes = e.dwFileAttributes;
    out.ftCreationTime   = e.ftCreationTime;
    out.ftLastAccessTime = e.ftLastAccessTime;
    out.ftLastWriteTime  = e.ftLastWriteTime;
    out.nFileSizeHigh    = e.nFileSizeHigh;
    out.nFileSizeLow     = e.nFileSizeLow;
    out.dwReserved0      = e.dwReserved0;
    const std::size_t n1 = std::min<std::size_t>(e.name.size(), MAX_PATH - 1);
    std::wmemcpy(out.cFileName, e.name.data(), n1);
    out.cFileName[n1] = L'\0';
    const std::size_t n2 = std::min<std::size_t>(e.altName.size(), 13);
    std::wmemcpy(out.cAlternateFileName, e.altName.data(), n2);
    out.cAlternateFileName[n2] = L'\0';
}

void FillWin32FindDataA(const CachedEntry& e, WIN32_FIND_DATAA& out) noexcept {
    std::memset(&out, 0, sizeof(out));
    out.dwFileAttributes = e.dwFileAttributes;
    out.ftCreationTime   = e.ftCreationTime;
    out.ftLastAccessTime = e.ftLastAccessTime;
    out.ftLastWriteTime  = e.ftLastWriteTime;
    out.nFileSizeHigh    = e.nFileSizeHigh;
    out.nFileSizeLow     = e.nFileSizeLow;
    out.dwReserved0      = e.dwReserved0;

    const std::size_t n1 = std::min<std::size_t>(e.name.size(), MAX_PATH - 1);
    bool ascii1 = true;
    for (std::size_t i = 0; i < n1; ++i) {
        const wchar_t c = e.name[i];
        if (c >= 0x80) { ascii1 = false; break; }
        out.cFileName[i] = static_cast<char>(c);
    }
    if (ascii1) {
        out.cFileName[n1] = '\0';
    } else {
        const UINT cp = FileApiCodePage();
        WideCharToMultiByte(cp, 0, e.name.c_str(), -1, out.cFileName, MAX_PATH, nullptr, nullptr);
        out.cFileName[MAX_PATH - 1] = '\0';
    }

    if (!e.altName.empty()) {
        const std::size_t n2 = std::min<std::size_t>(e.altName.size(), 13);
        bool ascii2 = true;
        for (std::size_t i = 0; i < n2; ++i) {
            const wchar_t c = e.altName[i];
            if (c >= 0x80) { ascii2 = false; break; }
            out.cAlternateFileName[i] = static_cast<char>(c);
        }
        if (ascii2) {
            out.cAlternateFileName[n2] = '\0';
        } else {
            const UINT cp = FileApiCodePage();
            WideCharToMultiByte(cp, 0, e.altName.c_str(), -1, out.cAlternateFileName, 14, nullptr, nullptr);
            out.cAlternateFileName[13] = '\0';
        }
    }
}

CachedEntry CaptureFindData(const WIN32_FIND_DATAW& d) {
    CachedEntry e{};
    e.dwFileAttributes = d.dwFileAttributes;
    e.ftCreationTime   = d.ftCreationTime;
    e.ftLastAccessTime = d.ftLastAccessTime;
    e.ftLastWriteTime  = d.ftLastWriteTime;
    e.nFileSizeHigh    = d.nFileSizeHigh;
    e.nFileSizeLow     = d.nFileSizeLow;
    e.dwReserved0      = d.dwReserved0;
    e.name             = d.cFileName;
    e.altName          = d.cAlternateFileName;
    e.nameLower.reserve(e.name.size());
    for (wchar_t c : e.name) e.nameLower.push_back(FastLowerW(c));
    return e;
}

bool EntryMatches(const VirtualFindState& st, const CachedEntry& e) noexcept {
    if (st.dirsOnly && !(e.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
        return false;
    }
    if (st.matchAll) return true;
    return WinWildcardMatch(st.patternLower.c_str(), e.nameLower.c_str());
}

bool IsProvablyNonExistentDir(const DirTable& table, std::wstring_view relDir) {
    std::size_t pos = relDir.find(L'\\');
    while (pos != std::wstring_view::npos) {
        std::wstring_view parent = relDir.substr(0, pos);
        const std::size_t nextSlash = relDir.find(L'\\', pos + 1);
        std::wstring_view child = (nextSlash == std::wstring_view::npos)
            ? relDir.substr(pos + 1)
            : relDir.substr(pos + 1, nextSlash - pos - 1);

        auto it = table.dirs.find(parent);
        if (it != table.dirs.end()) {
            auto cit = it->second.indexByLower.find(child);
            if (cit == it->second.indexByLower.end()) {
                return true;
            }
            const auto& entry = it->second.entries[cit->second];
            if (!(entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
                return true;
            }
        }
        pos = nextSlash;
    }
    return false;
}

int LookupPathInTable(const DirTable& table, std::wstring_view relPath, const CachedEntry*& outEntry, DWORD& outLastError) {
    const std::size_t slash = relPath.find_last_of(L'\\');
    if (slash == std::wstring_view::npos) {
        return -1;
    }
    std::wstring_view parent = relPath.substr(0, slash);
    std::wstring_view child  = relPath.substr(slash + 1);

    auto it = table.dirs.find(parent);
    if (it != table.dirs.end()) {
        auto cit = it->second.indexByLower.find(child);
        if (cit != it->second.indexByLower.end()) {
            outEntry = &it->second.entries[cit->second];
            return 1;
        }
        outLastError = ERROR_FILE_NOT_FOUND;
        return 0;
    }

    if (IsProvablyNonExistentDir(table, parent)) {
        outLastError = ERROR_PATH_NOT_FOUND;
        return 0;
    }
    return -1;
}

int TryServeFindFromTable(
    const std::shared_ptr<const DirTable>& table,
    std::wstring_view relDir,
    std::wstring_view patLower,
    bool matchAll,
    bool dirsOnly,
    LPWIN32_FIND_DATAW outData,
    HANDLE& outHandle)
{
    auto it = table->dirs.find(relDir);
    if (it == table->dirs.end()) {
        if (IsProvablyNonExistentDir(*table, relDir)) {
            SetLastError(ERROR_PATH_NOT_FOUND);
            outHandle = INVALID_HANDLE_VALUE;
            return 1;
        }
        return 0;
    }

    const CachedDir& dir = it->second;

    if (!matchAll && patLower.find(L'*') == std::wstring_view::npos && patLower.find(L'?') == std::wstring_view::npos) {
        auto cit = dir.indexByLower.find(patLower);
        if (cit == dir.indexByLower.end()) {
            SetLastError(ERROR_FILE_NOT_FOUND);
            outHandle = INVALID_HANDLE_VALUE;
            return 1;
        }
        const CachedEntry& e = dir.entries[cit->second];
        if (dirsOnly && !(e.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
            SetLastError(ERROR_FILE_NOT_FOUND);
            outHandle = INVALID_HANDLE_VALUE;
            return 1;
        }
        VirtualFindState* st = AllocVirtualHandle();
        if (!st) return 0;
        st->tableRef     = table;
        st->dir          = &dir;
        st->patternLower.assign(patLower);
        st->matchAll     = false;
        st->dirsOnly     = dirsOnly;
        st->nextIdx      = dir.entries.size();
        FillWin32FindData(e, *outData);
        SetLastError(ERROR_SUCCESS);
        outHandle = reinterpret_cast<HANDLE>(st);
        return 1;
    }

    VirtualFindState* st = AllocVirtualHandle();
    if (!st) return 0;
    st->tableRef = table;
    st->dir      = &dir;
    if (!matchAll) {
        st->patternLower.assign(patLower);
    } else {
        st->patternLower.clear();
    }
    st->matchAll = matchAll;
    st->dirsOnly = dirsOnly;
    st->nextIdx  = 0;

    while (st->nextIdx < dir.entries.size()) {
        const CachedEntry& e = dir.entries[st->nextIdx++];
        if (EntryMatches(*st, e)) {
            FillWin32FindData(e, *outData);
            SetLastError(ERROR_SUCCESS);
            outHandle = reinterpret_cast<HANDLE>(st);
            return 1;
        }
    }

    FreeVirtualHandle(st);
    SetLastError(ERROR_FILE_NOT_FOUND);
    outHandle = INVALID_HANDLE_VALUE;
    return 1;
}

// Unified core FindFirstFile handler (called from W and A detours)
// Returns:
//   1 = served from cache (outHandle & outData populated, SetLastError set)
//   0 = cache miss -> caller should invoke real API, and if outRecordDir is non-empty, register the real handle!
int CoreFindFirstPreCheck(
    LPCWSTR            lpFileNameW,
    FINDEX_SEARCH_OPS  fSearchOp,
    LPWIN32_FIND_DATAW outData,
    HANDLE&            outHandle,
    std::wstring&      outRecordDir)
{
    wchar_t normBuf[512];
    std::wstring_view relFull;
    std::wstring relFullHeap;
    int er = ExtractRelAssetPathView(lpFileNameW, normBuf, 512, relFull);
    if (er == 0) {
        return 0;
    }
    if (er < 0) {
        if (!ExtractRelAssetPath(lpFileNameW, relFullHeap)) {
            return 0;
        }
        relFull = relFullHeap;
    }

    const std::size_t slash = relFull.find_last_of(L'\\');
    if (slash == std::wstring_view::npos) {
        return 0;
    }
    std::wstring_view relDir   = relFull.substr(0, slash);
    std::wstring_view patLower = relFull.substr(slash + 1);
    if (patLower.empty() || patLower.find_first_of(L"<>\"") != std::wstring_view::npos) {
        return 0;
    }

    const bool matchAll = (patLower == L"*" || patLower == L"*.*");
    const bool dirsOnly = (fSearchOp == FindExSearchLimitToDirectories);

    if (g_replayMode) {
        std::shared_ptr<const DirTable> tbl;
        AcquireSRWLockShared(&g_frozenLock);
        tbl = g_frozenTable;
        ReleaseSRWLockShared(&g_frozenLock);

        if (tbl && TryServeFindFromTable(tbl, relDir, patLower, matchAll, dirsOnly, outData, outHandle) == 1) {
            g_findHits.fetch_add(1, std::memory_order_relaxed);
            return 1;
        }
        g_findMisses.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }

    // Passive Record Mode: check if already recorded earlier in this same launch!
    {
        AcquireSRWLockShared(&g_recLock);
        if (g_recTable) {
            auto it = g_recTable->dirs.find(relDir);
            if (it != g_recTable->dirs.end()) {
                auto miniTbl = std::make_shared<DirTable>();
                std::wstring relDirStr(relDir);
                CachedDir& dst = miniTbl->dirs[relDirStr];
                dst.entries      = it->second.entries;
                dst.indexByLower = it->second.indexByLower;
                ReleaseSRWLockShared(&g_recLock);

                if (TryServeFindFromTable(miniTbl, relDirStr, patLower, matchAll, dirsOnly, outData, outHandle) == 1) {
                    g_findHits.fetch_add(1, std::memory_order_relaxed);
                    return 1;
                }
                g_findMisses.fetch_add(1, std::memory_order_relaxed);
                return 0;
            }
            if (IsProvablyNonExistentDir(*g_recTable, relDir)) {
                ReleaseSRWLockShared(&g_recLock);
                g_findHits.fetch_add(1, std::memory_order_relaxed);
                SetLastError(ERROR_PATH_NOT_FOUND);
                outHandle = INVALID_HANDLE_VALUE;
                return 1;
            }
        }
        ReleaseSRWLockShared(&g_recLock);
    }

    g_findMisses.fetch_add(1, std::memory_order_relaxed);
    if (matchAll && !dirsOnly) {
        outRecordDir.assign(relDir);
    }
    return 0;
}

void RegisterActiveRecord(HANDLE realH, std::wstring&& relDir, const WIN32_FIND_DATAW& firstEntry) {
    ActiveRecordState rec;
    rec.relDir = std::move(relDir);
    rec.entries.reserve(32);
    rec.entries.push_back(CaptureFindData(firstEntry));
    AcquireSRWLockExclusive(&g_activeRecLock);
    g_activeRecords[realH] = std::move(rec);
    ReleaseSRWLockExclusive(&g_activeRecLock);
}

BOOL ServeVirtualFindNextW(HANDLE hFindFile, LPWIN32_FIND_DATAW lpFindFileData) noexcept {
    if (!lpFindFileData) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    auto* st = reinterpret_cast<VirtualFindState*>(hFindFile);
    const CachedDir* dir = st->dir;
    if (!dir) {
        SetLastError(ERROR_NO_MORE_FILES);
        return FALSE;
    }
    while (st->nextIdx < dir->entries.size()) {
        const CachedEntry& e = dir->entries[st->nextIdx++];
        if (EntryMatches(*st, e)) {
            FillWin32FindData(e, *lpFindFileData);
            SetLastError(ERROR_SUCCESS);
            return TRUE;
        }
    }
    SetLastError(ERROR_NO_MORE_FILES);
    return FALSE;
}

BOOL ServeVirtualFindNextA(HANDLE hFindFile, LPWIN32_FIND_DATAA lpFindFileData) noexcept {
    if (!lpFindFileData) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    auto* st = reinterpret_cast<VirtualFindState*>(hFindFile);
    const CachedDir* dir = st->dir;
    if (!dir) {
        SetLastError(ERROR_NO_MORE_FILES);
        return FALSE;
    }
    while (st->nextIdx < dir->entries.size()) {
        const CachedEntry& e = dir->entries[st->nextIdx++];
        if (EntryMatches(*st, e)) {
            FillWin32FindDataA(e, *lpFindFileData);
            SetLastError(ERROR_SUCCESS);
            return TRUE;
        }
    }
    SetLastError(ERROR_NO_MORE_FILES);
    return FALSE;
}

void RecordFindNextResult(HANDLE realH, BOOL ok, DWORD lastErr, const WIN32_FIND_DATAW* entry) {
    AcquireSRWLockExclusive(&g_activeRecLock);
    auto it = g_activeRecords.find(realH);
    if (it != g_activeRecords.end()) {
        if (ok && entry) {
            it->second.entries.push_back(CaptureFindData(*entry));
        } else if (!ok && lastErr == ERROR_NO_MORE_FILES) {
            it->second.reachedEnd = true;
        }
    }
    ReleaseSRWLockExclusive(&g_activeRecLock);
}

// Unified attribute lookup: returns 1 (found, fills outData), 0 (not found, sets outErr), -1 (unknown)
int CoreLookupAttrW(LPCWSTR lpFileNameW, WIN32_FILE_ATTRIBUTE_DATA& outData, DWORD& outErr) {
    wchar_t normBuf[512];
    std::wstring_view rel;
    std::wstring relHeap;
    int er = ExtractRelAssetPathView(lpFileNameW, normBuf, 512, rel);
    if (er == 0) {
        return -1;
    }
    if (er < 0) {
        if (!ExtractRelAssetPath(lpFileNameW, relHeap)) {
            return -1;
        }
        rel = relHeap;
    }

    auto copyAttr = [](const CachedEntry& e, WIN32_FILE_ATTRIBUTE_DATA& dst) {
        dst.dwFileAttributes = e.dwFileAttributes;
        dst.ftCreationTime   = e.ftCreationTime;
        dst.ftLastAccessTime = e.ftLastAccessTime;
        dst.ftLastWriteTime  = e.ftLastWriteTime;
        dst.nFileSizeHigh    = e.nFileSizeHigh;
        dst.nFileSizeLow     = e.nFileSizeLow;
    };

    if (g_replayMode) {
        // Lookup directly under shared SRW lock without copying shared_ptr (zero atomic refcount overhead)
        AcquireSRWLockShared(&g_frozenLock);
        if (g_frozenTable) {
            const CachedEntry* ent = nullptr;
            int r = LookupPathInTable(*g_frozenTable, rel, ent, outErr);
            if (r == 1) {
                copyAttr(*ent, outData);
                ReleaseSRWLockShared(&g_frozenLock);
                g_attrHits.fetch_add(1, std::memory_order_relaxed);
                return 1;
            }
            if (r == 0) {
                ReleaseSRWLockShared(&g_frozenLock);
                g_attrHits.fetch_add(1, std::memory_order_relaxed);
                return 0;
            }
        }
        ReleaseSRWLockShared(&g_frozenLock);
    } else {
        AcquireSRWLockShared(&g_recLock);
        if (g_recTable) {
            const CachedEntry* ent = nullptr;
            int r = LookupPathInTable(*g_recTable, rel, ent, outErr);
            if (r == 1) {
                copyAttr(*ent, outData);
                ReleaseSRWLockShared(&g_recLock);
                g_attrHits.fetch_add(1, std::memory_order_relaxed);
                return 1;
            }
            if (r == 0) {
                ReleaseSRWLockShared(&g_recLock);
                g_attrHits.fetch_add(1, std::memory_order_relaxed);
                return 0;
            }
        }
        ReleaseSRWLockShared(&g_recLock);
    }

    g_attrMisses.fetch_add(1, std::memory_order_relaxed);
    return -1;
}

// ============================================================================
// Binary Disk Persistence
// ============================================================================
#pragma pack(push, 1)
struct DirCacheHeader {
    std::uint32_t magic;
    std::uint32_t version;
    std::uint64_t fpHi;
    std::uint64_t fpLo;
    std::uint32_t dirCount;
    std::uint32_t totalEntries;
};
#pragma pack(pop)

bool LoadDirCacheFromDisk(const std::wstring& path, const Hash128& expectedFp, std::shared_ptr<const DirTable>& outTable) {
    const std::uint64_t t0 = NowMs();
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;

    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart < static_cast<LONGLONG>(sizeof(DirCacheHeader)) || sz.QuadPart > 512LL * 1024 * 1024) {
        CloseHandle(h);
        return false;
    }

    std::vector<std::uint8_t> buf(static_cast<std::size_t>(sz.QuadPart));
    std::size_t totalRead = 0;
    while (totalRead < buf.size()) {
        DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(buf.size() - totalRead, 64 * 1024 * 1024));
        DWORD got = 0;
        if (!ReadFile(h, buf.data() + totalRead, chunk, &got, nullptr) || got == 0) {
            CloseHandle(h);
            return false;
        }
        totalRead += got;
    }
    CloseHandle(h);

    const std::uint8_t* ptr = buf.data();
    const std::uint8_t* end = buf.data() + buf.size();

    DirCacheHeader hdr{};
    std::memcpy(&hdr, ptr, sizeof(hdr));
    ptr += sizeof(hdr);

    if (hdr.magic != kDirCacheMagic || hdr.version != kDirCacheVersion) {
        SFS_LOG("[DirCache] Cache header mismatch, will rebuild.");
        return false;
    }
    if (hdr.fpHi != expectedFp.hi || hdr.fpLo != expectedFp.lo) {
        SFS_LOG("[DirCache] Environment fingerprint changed (mods/overwrite updated), will rebuild.");
        return false;
    }

    auto tbl = std::make_shared<DirTable>();
    tbl->dirs.reserve(hdr.dirCount + 64);
    tbl->totalEntries = hdr.totalEntries;

    for (std::uint32_t d = 0; d < hdr.dirCount; ++d) {
        if (ptr + 6 > end) return false;
        std::uint16_t dirLen = 0;
        std::uint32_t entCount = 0;
        std::memcpy(&dirLen, ptr, 2); ptr += 2;
        std::memcpy(&entCount, ptr, 4); ptr += 4;
        const std::size_t dirBytes = static_cast<std::size_t>(dirLen) * sizeof(wchar_t);
        if (ptr + dirBytes > end) return false;

        std::wstring relDir(reinterpret_cast<const wchar_t*>(ptr), dirLen);
        ptr += dirBytes;

        CachedDir cd;
        cd.entries.resize(entCount);
        cd.indexByLower.reserve(entCount + 4);

        for (std::uint32_t i = 0; i < entCount; ++i) {
            if (ptr + sizeof(DiskEntryFixed) > end) return false;
            DiskEntryFixed de{};
            std::memcpy(&de, ptr, sizeof(de));
            ptr += sizeof(de);

            const std::size_t nb = static_cast<std::size_t>(de.nameLen) * sizeof(wchar_t);
            const std::size_t ab = static_cast<std::size_t>(de.altLen) * sizeof(wchar_t);
            if (ptr + nb + ab > end) return false;

            CachedEntry& e = cd.entries[i];
            e.dwFileAttributes = de.dwFileAttributes;
            e.ftCreationTime   = de.ftCreationTime;
            e.ftLastAccessTime = de.ftLastAccessTime;
            e.ftLastWriteTime  = de.ftLastWriteTime;
            e.nFileSizeHigh    = de.nFileSizeHigh;
            e.nFileSizeLow     = de.nFileSizeLow;
            e.dwReserved0      = de.dwReserved0;
            e.name.assign(reinterpret_cast<const wchar_t*>(ptr), de.nameLen);
            ptr += nb;
            e.altName.assign(reinterpret_cast<const wchar_t*>(ptr), de.altLen);
            ptr += ab;
            e.nameLower.reserve(e.name.size());
            for (wchar_t c : e.name) e.nameLower.push_back(FastLowerW(c));
            cd.indexByLower.emplace(e.nameLower, i);
        }

        tbl->dirs.emplace(std::move(relDir), std::move(cd));
    }

    outTable = std::move(tbl);
    g_loadMs = NowMs() - t0;
    return true;
}

bool SaveDirCacheToDisk(const std::wstring& path, const Hash128& fp, const DirTable& tbl) {
    const std::uint64_t t0 = NowMs();
    std::vector<std::uint8_t> buf;
    buf.reserve(static_cast<std::size_t>(tbl.totalEntries) * 96 + 4096);

    auto appendBytes = [&](const void* src, std::size_t n) {
        const auto* p = static_cast<const std::uint8_t*>(src);
        buf.insert(buf.end(), p, p + n);
    };

    DirCacheHeader hdr{};
    hdr.magic        = kDirCacheMagic;
    hdr.version      = kDirCacheVersion;
    hdr.fpHi         = fp.hi;
    hdr.fpLo         = fp.lo;
    hdr.dirCount     = static_cast<std::uint32_t>(tbl.dirs.size());
    hdr.totalEntries = tbl.totalEntries;
    appendBytes(&hdr, sizeof(hdr));

    for (const auto& kv : tbl.dirs) {
        const std::wstring& relDir = kv.first;
        const CachedDir& cd = kv.second;
        const std::uint16_t dirLen = static_cast<std::uint16_t>(std::min<std::size_t>(relDir.size(), 65535));
        const std::uint32_t entCount = static_cast<std::uint32_t>(cd.entries.size());
        appendBytes(&dirLen, 2);
        appendBytes(&entCount, 4);
        appendBytes(relDir.data(), static_cast<std::size_t>(dirLen) * sizeof(wchar_t));

        for (const auto& e : cd.entries) {
            DiskEntryFixed de{};
            de.dwFileAttributes = e.dwFileAttributes;
            de.ftCreationTime   = e.ftCreationTime;
            de.ftLastAccessTime = e.ftLastAccessTime;
            de.ftLastWriteTime  = e.ftLastWriteTime;
            de.nFileSizeHigh    = e.nFileSizeHigh;
            de.nFileSizeLow     = e.nFileSizeLow;
            de.dwReserved0      = e.dwReserved0;
            de.nameLen          = static_cast<std::uint16_t>(std::min<std::size_t>(e.name.size(), 65535));
            de.altLen           = static_cast<std::uint16_t>(std::min<std::size_t>(e.altName.size(), 65535));
            appendBytes(&de, sizeof(de));
            appendBytes(e.name.data(), static_cast<std::size_t>(de.nameLen) * sizeof(wchar_t));
            appendBytes(e.altName.data(), static_cast<std::size_t>(de.altLen) * sizeof(wchar_t));
        }
    }

    std::wstring tmpPath = path + L".tmp";
    HANDLE h = CreateFileW(tmpPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;

    std::size_t writtenTotal = 0;
    while (writtenTotal < buf.size()) {
        DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(buf.size() - writtenTotal, 64 * 1024 * 1024));
        DWORD written = 0;
        if (!WriteFile(h, buf.data() + writtenTotal, chunk, &written, nullptr) || written == 0) {
            CloseHandle(h);
            DeleteFileW(tmpPath.c_str());
            return false;
        }
        writtenTotal += written;
    }
    CloseHandle(h);

    if (!MoveFileExW(tmpPath.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(tmpPath.c_str());
        return false;
    }

    g_saveMs = NowMs() - t0;
    g_savedToDisk = true;
    return true;
}

// ============================================================================
// Hooked Win32 APIs (kernelbase.dll — Wide & ANSI)
// ============================================================================
HANDLE WINAPI hkFindFirstFileExW(
    LPCWSTR            lpFileName,
    FINDEX_INFO_LEVELS fInfoLevelId,
    LPVOID             lpFindFileData,
    FINDEX_SEARCH_OPS  fSearchOp,
    LPVOID             lpSearchFilter,
    DWORD              dwAdditionalFlags)
{
    if (t_inHook || !g_active.load(std::memory_order_acquire) || !lpFileName || !lpFindFileData ||
        (fInfoLevelId != FindExInfoStandard && fInfoLevelId != FindExInfoBasic) ||
        (fSearchOp != FindExSearchNameMatch && fSearchOp != FindExSearchLimitToDirectories) ||
        lpSearchFilter != nullptr) {
        return oFindFirstFileExW(lpFileName, fInfoLevelId, lpFindFileData, fSearchOp, lpSearchFilter, dwAdditionalFlags);
    }

    ReentrancyGuard guard;
    auto* outData = static_cast<LPWIN32_FIND_DATAW>(lpFindFileData);
    HANDLE vh = INVALID_HANDLE_VALUE;
    std::wstring recDir;
    if (CoreFindFirstPreCheck(lpFileName, fSearchOp, outData, vh, recDir) == 1) {
        return vh;
    }

    HANDLE realH = oFindFirstFileExW(lpFileName, fInfoLevelId, lpFindFileData, fSearchOp, lpSearchFilter, dwAdditionalFlags);
    const DWORD lastErr = GetLastError();
    if (realH != INVALID_HANDLE_VALUE && !recDir.empty()) {
        RegisterActiveRecord(realH, std::move(recDir), *outData);
    }
    SetLastError(lastErr);
    return realH;
}

HANDLE WINAPI hkFindFirstFileW(LPCWSTR lpFileName, LPWIN32_FIND_DATAW lpFindFileData) {
    if (t_inHook || !g_active.load(std::memory_order_acquire) || !lpFileName || !lpFindFileData) {
        return oFindFirstFileW(lpFileName, lpFindFileData);
    }

    ReentrancyGuard guard;
    HANDLE vh = INVALID_HANDLE_VALUE;
    std::wstring recDir;
    if (CoreFindFirstPreCheck(lpFileName, FindExSearchNameMatch, lpFindFileData, vh, recDir) == 1) {
        return vh;
    }

    HANDLE realH = oFindFirstFileW(lpFileName, lpFindFileData);
    const DWORD lastErr = GetLastError();
    if (realH != INVALID_HANDLE_VALUE && !recDir.empty()) {
        RegisterActiveRecord(realH, std::move(recDir), *lpFindFileData);
    }
    SetLastError(lastErr);
    return realH;
}

HANDLE WINAPI hkFindFirstFileExA(
    LPCSTR             lpFileName,
    FINDEX_INFO_LEVELS fInfoLevelId,
    LPVOID             lpFindFileData,
    FINDEX_SEARCH_OPS  fSearchOp,
    LPVOID             lpSearchFilter,
    DWORD              dwAdditionalFlags)
{
    if (t_inHook || !g_active.load(std::memory_order_acquire) || !lpFileName || !lpFindFileData ||
        (fInfoLevelId != FindExInfoStandard && fInfoLevelId != FindExInfoBasic) ||
        (fSearchOp != FindExSearchNameMatch && fSearchOp != FindExSearchLimitToDirectories) ||
        lpSearchFilter != nullptr) {
        return oFindFirstFileExA(lpFileName, fInfoLevelId, lpFindFileData, fSearchOp, lpSearchFilter, dwAdditionalFlags);
    }

    ReentrancyGuard guard;
    wchar_t wideBuf[512];
    std::wstring wideHeap;
    LPCWSTR widePath = AnsiToWideStack(lpFileName, wideBuf, 512, wideHeap);
    WIN32_FIND_DATAW wData{};
    HANDLE vh = INVALID_HANDLE_VALUE;
    std::wstring recDir;
    if (CoreFindFirstPreCheck(widePath, fSearchOp, &wData, vh, recDir) == 1) {
        if (vh != INVALID_HANDLE_VALUE) {
            FindDataWToA(wData, *static_cast<LPWIN32_FIND_DATAA>(lpFindFileData));
        }
        return vh;
    }

    // When recording a directory from an ANSI call, invoke oFindFirstFileExW so we capture
    // lossless UTF-16 filenames (preserving Korean/Japanese/accented names for OAR's W calls).
    if (!recDir.empty()) {
        HANDLE realH = oFindFirstFileExW(widePath, fInfoLevelId, &wData, fSearchOp, lpSearchFilter, dwAdditionalFlags);
        const DWORD lastErr = GetLastError();
        if (realH != INVALID_HANDLE_VALUE) {
            FindDataWToA(wData, *static_cast<LPWIN32_FIND_DATAA>(lpFindFileData));
            RegisterActiveRecord(realH, std::move(recDir), wData);
        }
        SetLastError(lastErr);
        return realH;
    }

    return oFindFirstFileExA(lpFileName, fInfoLevelId, lpFindFileData, fSearchOp, lpSearchFilter, dwAdditionalFlags);
}

HANDLE WINAPI hkFindFirstFileA(LPCSTR lpFileName, LPWIN32_FIND_DATAA lpFindFileData) {
    if (t_inHook || !g_active.load(std::memory_order_acquire) || !lpFileName || !lpFindFileData) {
        return oFindFirstFileA(lpFileName, lpFindFileData);
    }

    ReentrancyGuard guard;
    wchar_t wideBuf[512];
    std::wstring wideHeap;
    LPCWSTR widePath = AnsiToWideStack(lpFileName, wideBuf, 512, wideHeap);
    WIN32_FIND_DATAW wData{};
    HANDLE vh = INVALID_HANDLE_VALUE;
    std::wstring recDir;
    if (CoreFindFirstPreCheck(widePath, FindExSearchNameMatch, &wData, vh, recDir) == 1) {
        if (vh != INVALID_HANDLE_VALUE) {
            FindDataWToA(wData, *lpFindFileData);
        }
        return vh;
    }

    if (!recDir.empty()) {
        HANDLE realH = oFindFirstFileW(widePath, &wData);
        const DWORD lastErr = GetLastError();
        if (realH != INVALID_HANDLE_VALUE) {
            FindDataWToA(wData, *lpFindFileData);
            RegisterActiveRecord(realH, std::move(recDir), wData);
        }
        SetLastError(lastErr);
        return realH;
    }

    return oFindFirstFileA(lpFileName, lpFindFileData);
}

BOOL WINAPI hkFindNextFileW(HANDLE hFindFile, LPWIN32_FIND_DATAW lpFindFileData) {
    if (IsVirtualHandle(hFindFile)) {
        return ServeVirtualFindNextW(hFindFile, lpFindFileData);
    }
    if (t_inHook || g_replayMode || !g_active.load(std::memory_order_acquire)) {
        return oFindNextFileW(hFindFile, lpFindFileData);
    }

    ReentrancyGuard guard;
    BOOL ok = oFindNextFileW(hFindFile, lpFindFileData);
    const DWORD lastErr = GetLastError();
    RecordFindNextResult(hFindFile, ok, lastErr, lpFindFileData);
    SetLastError(lastErr);
    return ok;
}

BOOL WINAPI hkFindNextFileA(HANDLE hFindFile, LPWIN32_FIND_DATAA lpFindFileData) {
    if (IsVirtualHandle(hFindFile)) {
        return ServeVirtualFindNextA(hFindFile, lpFindFileData);
    }
    if (t_inHook || g_replayMode || !g_active.load(std::memory_order_acquire)) {
        return oFindNextFileA(hFindFile, lpFindFileData);
    }

    ReentrancyGuard guard;
    bool isTracked = false;
    AcquireSRWLockShared(&g_activeRecLock);
    isTracked = (g_activeRecords.find(hFindFile) != g_activeRecords.end());
    ReleaseSRWLockShared(&g_activeRecLock);

    if (isTracked) {
        WIN32_FIND_DATAW wData{};
        BOOL ok = oFindNextFileW(hFindFile, &wData);
        const DWORD lastErr = GetLastError();
        if (ok && lpFindFileData) {
            FindDataWToA(wData, *lpFindFileData);
            RecordFindNextResult(hFindFile, TRUE, lastErr, &wData);
        } else {
            RecordFindNextResult(hFindFile, FALSE, lastErr, nullptr);
        }
        SetLastError(lastErr);
        return ok;
    }

    return oFindNextFileA(hFindFile, lpFindFileData);
}

BOOL WINAPI hkFindClose(HANDLE hFindFile) {
    if (IsVirtualHandle(hFindFile)) {
        FreeVirtualHandle(reinterpret_cast<VirtualFindState*>(hFindFile));
        SetLastError(ERROR_SUCCESS);
        return TRUE;
    }

    if (!t_inHook && !g_replayMode) {
        ReentrancyGuard guard;
        ActiveRecordState finished;
        bool commit = false;

        AcquireSRWLockExclusive(&g_activeRecLock);
        auto it = g_activeRecords.find(hFindFile);
        if (it != g_activeRecords.end()) {
            if (it->second.reachedEnd) {
                finished = std::move(it->second);
                commit = true;
            }
            g_activeRecords.erase(it);
        }
        ReleaseSRWLockExclusive(&g_activeRecLock);

        if (commit && g_active.load(std::memory_order_acquire)) {
            CachedDir cd;
            cd.entries = std::move(finished.entries);
            cd.indexByLower.reserve(cd.entries.size() + 4);
            for (std::uint32_t i = 0; i < cd.entries.size(); ++i) {
                cd.indexByLower.emplace(cd.entries[i].nameLower, i);
            }

            const std::uint32_t newCount = static_cast<std::uint32_t>(cd.entries.size());
            AcquireSRWLockExclusive(&g_recLock);
            if (g_recTable) {
                auto prev = g_recTable->dirs.find(finished.relDir);
                if (prev != g_recTable->dirs.end()) {
                    g_recTable->totalEntries -= static_cast<std::uint32_t>(prev->second.entries.size());
                    prev->second = std::move(cd);
                } else {
                    g_recTable->dirs.emplace(std::move(finished.relDir), std::move(cd));
                }
                g_recTable->totalEntries += newCount;
                g_dirty = true;
            }
            ReleaseSRWLockExclusive(&g_recLock);
        }
    }

    return oFindClose(hFindFile);
}

DWORD WINAPI hkGetFileAttributesW(LPCWSTR lpFileName) {
    if (t_inHook || !g_active.load(std::memory_order_acquire) || !lpFileName) {
        return oGetFileAttributesW(lpFileName);
    }
    ReentrancyGuard guard;
    WIN32_FILE_ATTRIBUTE_DATA data{};
    DWORD err = ERROR_SUCCESS;
    int r = CoreLookupAttrW(lpFileName, data, err);
    if (r == 1) { SetLastError(ERROR_SUCCESS); return data.dwFileAttributes; }
    if (r == 0) { SetLastError(err); return INVALID_FILE_ATTRIBUTES; }
    return oGetFileAttributesW(lpFileName);
}

DWORD WINAPI hkGetFileAttributesA(LPCSTR lpFileName) {
    if (t_inHook || !g_active.load(std::memory_order_acquire) || !lpFileName) {
        return oGetFileAttributesA(lpFileName);
    }
    ReentrancyGuard guard;
    wchar_t wideBuf[512];
    std::wstring wideHeap;
    LPCWSTR widePath = AnsiToWideStack(lpFileName, wideBuf, 512, wideHeap);
    WIN32_FILE_ATTRIBUTE_DATA data{};
    DWORD err = ERROR_SUCCESS;
    int r = CoreLookupAttrW(widePath, data, err);
    if (r == 1) { SetLastError(ERROR_SUCCESS); return data.dwFileAttributes; }
    if (r == 0) { SetLastError(err); return INVALID_FILE_ATTRIBUTES; }
    return oGetFileAttributesA(lpFileName);
}

BOOL WINAPI hkGetFileAttributesExW(
    LPCWSTR                lpFileName,
    GET_FILEEX_INFO_LEVELS fInfoLevelId,
    LPVOID                 lpFileInformation)
{
    if (t_inHook || !g_active.load(std::memory_order_acquire) || !lpFileName ||
        !lpFileInformation || fInfoLevelId != GetFileExInfoStandard) {
        return oGetFileAttributesExW(lpFileName, fInfoLevelId, lpFileInformation);
    }
    ReentrancyGuard guard;
    WIN32_FILE_ATTRIBUTE_DATA data{};
    DWORD err = ERROR_SUCCESS;
    int r = CoreLookupAttrW(lpFileName, data, err);
    if (r == 1) {
        *static_cast<WIN32_FILE_ATTRIBUTE_DATA*>(lpFileInformation) = data;
        SetLastError(ERROR_SUCCESS);
        return TRUE;
    }
    if (r == 0) { SetLastError(err); return FALSE; }
    return oGetFileAttributesExW(lpFileName, fInfoLevelId, lpFileInformation);
}

BOOL WINAPI hkGetFileAttributesExA(
    LPCSTR                 lpFileName,
    GET_FILEEX_INFO_LEVELS fInfoLevelId,
    LPVOID                 lpFileInformation)
{
    if (t_inHook || !g_active.load(std::memory_order_acquire) || !lpFileName ||
        !lpFileInformation || fInfoLevelId != GetFileExInfoStandard) {
        return oGetFileAttributesExA(lpFileName, fInfoLevelId, lpFileInformation);
    }
    ReentrancyGuard guard;
    wchar_t wideBuf[512];
    std::wstring wideHeap;
    LPCWSTR widePath = AnsiToWideStack(lpFileName, wideBuf, 512, wideHeap);
    WIN32_FILE_ATTRIBUTE_DATA data{};
    DWORD err = ERROR_SUCCESS;
    int r = CoreLookupAttrW(widePath, data, err);
    if (r == 1) {
        *static_cast<WIN32_FILE_ATTRIBUTE_DATA*>(lpFileInformation) = data;
        SetLastError(ERROR_SUCCESS);
        return TRUE;
    }
    if (r == 0) { SetLastError(err); return FALSE; }
    return oGetFileAttributesExA(lpFileName, fInfoLevelId, lpFileInformation);
}

} // namespace

bool WinWildcardMatch(const wchar_t* p, const wchar_t* s) noexcept {
    if (!p || !s) return false;
    if ((p[0] == L'*' && p[1] == L'\0') || (p[0] == L'*' && p[1] == L'.' && p[2] == L'*' && p[3] == L'\0')) {
        return true;
    }
    const wchar_t* starP = nullptr;
    const wchar_t* starS = nullptr;
    while (*s) {
        if (*p == L'*') {
            starP = p++;
            starS = s;
        } else if (*p == L'?' || *p == *s) {
            ++p;
            ++s;
        } else if (starP) {
            p = starP + 1;
            s = ++starS;
        } else {
            return false;
        }
    }
    while (*p == L'*') ++p;
    return *p == L'\0';
}

bool InstallKernelbaseHooks() {
    HMODULE hKb = GetModuleHandleW(L"kernelbase.dll");
    if (!hKb) hKb = GetModuleHandleW(L"kernel32.dll");
    if (!hKb) {
        SFS_LOG("[DirCache] ERROR: kernelbase.dll not found.");
        return false;
    }

    auto hookFn = [&](const char* name, void* detour, void** orig) -> bool {
        void* target = reinterpret_cast<void*>(GetProcAddress(hKb, name));
        if (!target) {
            SFS_LOG("[DirCache] WARN: %s not found on kernelbase.", name);
            return true;
        }
        MH_STATUS st = MH_CreateHook(target, detour, orig);
        if (st != MH_OK && st != MH_ERROR_ALREADY_CREATED) {
            SFS_LOG("[DirCache] ERROR: MH_CreateHook(%s) failed (%d).", name, static_cast<int>(st));
            return false;
        }
        st = MH_EnableHook(target);
        if (st != MH_OK && st != MH_ERROR_ENABLED) {
            SFS_LOG("[DirCache] ERROR: MH_EnableHook(%s) failed (%d).", name, static_cast<int>(st));
            return false;
        }
        return true;
    };

    bool ok = true;
    ok &= hookFn("FindFirstFileExW",     reinterpret_cast<void*>(&hkFindFirstFileExW),     reinterpret_cast<void**>(&oFindFirstFileExW));
    ok &= hookFn("FindFirstFileW",       reinterpret_cast<void*>(&hkFindFirstFileW),       reinterpret_cast<void**>(&oFindFirstFileW));
    ok &= hookFn("FindNextFileW",        reinterpret_cast<void*>(&hkFindNextFileW),        reinterpret_cast<void**>(&oFindNextFileW));
    ok &= hookFn("FindFirstFileExA",     reinterpret_cast<void*>(&hkFindFirstFileExA),     reinterpret_cast<void**>(&oFindFirstFileExA));
    ok &= hookFn("FindFirstFileA",       reinterpret_cast<void*>(&hkFindFirstFileA),       reinterpret_cast<void**>(&oFindFirstFileA));
    ok &= hookFn("FindNextFileA",        reinterpret_cast<void*>(&hkFindNextFileA),        reinterpret_cast<void**>(&oFindNextFileA));
    ok &= hookFn("FindClose",            reinterpret_cast<void*>(&hkFindClose),            reinterpret_cast<void**>(&oFindClose));
    ok &= hookFn("GetFileAttributesW",   reinterpret_cast<void*>(&hkGetFileAttributesW),   reinterpret_cast<void**>(&oGetFileAttributesW));
    ok &= hookFn("GetFileAttributesExW", reinterpret_cast<void*>(&hkGetFileAttributesExW), reinterpret_cast<void**>(&oGetFileAttributesExW));
    ok &= hookFn("GetFileAttributesA",   reinterpret_cast<void*>(&hkGetFileAttributesA),   reinterpret_cast<void**>(&oGetFileAttributesA));
    ok &= hookFn("GetFileAttributesExA", reinterpret_cast<void*>(&hkGetFileAttributesExA), reinterpret_cast<void**>(&oGetFileAttributesExA));

    if (ok) {
        g_active.store(true, std::memory_order_release);
        SFS_LOG("[DirCache] Hooks installed on kernelbase.dll (11 Wide+ANSI APIs).");
    }
    return ok;
}

bool InitDirCache(const Hash128& envFingerprint, bool forceRebuild) {
    if (!InitHandlePool()) {
        SFS_LOG("[DirCache] ERROR: VirtualAlloc handle pool failed.");
        return false;
    }

    g_envFingerprint   = envFingerprint;
    g_dirCacheFilePath = g_cacheDir + L"\\SkyrimFastStart_DirCache.bin";
    g_replayMode       = false;
    g_dirty            = false;

    if (!forceRebuild) {
        std::shared_ptr<const DirTable> loaded;
        if (LoadDirCacheFromDisk(g_dirCacheFilePath, envFingerprint, loaded)) {
            AcquireSRWLockExclusive(&g_frozenLock);
            g_frozenTable = loaded;
            ReleaseSRWLockExclusive(&g_frozenLock);
            g_replayMode = true;
            SFS_LOG("[DirCache] Loaded disk snapshot in %llu ms (%u dirs, %u entries) -> REPLAY MODE",
                    static_cast<unsigned long long>(g_loadMs),
                    static_cast<unsigned>(loaded->dirs.size()),
                    static_cast<unsigned>(loaded->totalEntries));
        }
    } else {
        SFS_LOG("[DirCache] ForceRebuild active -> RECORD MODE");
    }

    if (!g_replayMode) {
        AcquireSRWLockExclusive(&g_recLock);
        g_recTable = std::make_shared<DirTable>();
        g_recTable->dirs.reserve(16384);
        ReleaseSRWLockExclusive(&g_recLock);
        SFS_LOG("[DirCache] No valid disk snapshot -> passive RECORD MODE (will save at DataLoaded)");
    }

    return InstallKernelbaseHooks();
}

bool InitDirCacheV2(const FingerprintResult& fp, bool forceRebuild, IncrementalBuildStats* outStats) {
    if (fp.unsafeToCache) {
        g_replayMode = false;
        g_dirty      = false;
        SFS_LOG("[DirCache] WARN: Unsafe MO2/USVFS state (modlist.txt unavailable); DirCache bypassed for this launch to prevent stale cache.");
        return false;
    }

    if (!InitHandlePool()) {
        SFS_LOG("[DirCache] ERROR: VirtualAlloc handle pool failed.");
        return false;
    }

    g_envFingerprint   = fp.dirFingerprint;
    g_dirCacheFilePath = g_cacheDir + L"\\SkyrimFastStart_DirCache.bin";
    g_replayMode       = false;
    g_dirty            = false;

    if (forceRebuild) {
        DeleteFileW(g_dirCacheFilePath.c_str());
        const std::uint32_t clearedCards = ClearModCardsCache();
        SFS_LOG("[DirCache] ForceRebuild active: cleared %u cached card(s) and DirCache snapshot.",
                static_cast<unsigned>(clearedCards));
    }

    // 1. Incremental per-MOD path: reuse unchanged mod cards (~31 ms) + merge in MO2 priority order (~94 ms).
    //    No separate merged DirCache.bin snapshot is needed.
    if (!fp.detectedMo2Root.empty() && !fp.layers.empty()) {
        std::shared_ptr<const DirTable> builtTable;
        IncrementalBuildStats stats{};
        if (BuildMergedDirTableIncremental(fp, forceRebuild, builtTable, stats)) {
            if (outStats) *outStats = stats;

            AcquireSRWLockExclusive(&g_frozenLock);
            g_frozenTable = builtTable;
            ReleaseSRWLockExclusive(&g_frozenLock);
            g_replayMode = true;

            SFS_LOG("[DirCache] ModCards build complete (%u dirs, %u entries) -> REPLAY MODE",
                    static_cast<unsigned>(stats.mergedDirs),
                    static_cast<unsigned>(stats.mergedEntries));
            return InstallKernelbaseHooks();
        }
    }

    // 2. Safety guard: if running under MO2 USVFS but ModOrganizer.ini wasn't found, do NOT fall back
    //    to a blind single snapshot (switching profiles or UI mods could replay stale directory lists!).
    if (fp.underUsvfs && fp.detectedMo2Root.empty()) {
        SFS_LOG("[DirCache] WARN: MO2 detected (usvfs_x64.dll), but ModOrganizer.ini was not found.");
        SFS_LOG("[DirCache] WARN: Skipping DirCache to prevent stale cache across profile/mod changes. Set MO2Root= in SkyrimFastStart.ini to enable.");
        return false;
    }

    // 2.5 Non-MO2 fast path (Vortex / NMM / Wrye Bash / manual):
    //     Try loading an existing valid snapshot first; if missing/stale, actively scan Data\
    //     on up to 8 threads, save immediately, and enter REPLAY MODE on the very first launch!
    if (!fp.underUsvfs && fp.detectedMo2Root.empty()) {
        if (!forceRebuild) {
            std::shared_ptr<const DirTable> loaded;
            if (LoadDirCacheFromDisk(g_dirCacheFilePath, fp.dirFingerprint, loaded)) {
                AcquireSRWLockExclusive(&g_frozenLock);
                g_frozenTable = loaded;
                ReleaseSRWLockExclusive(&g_frozenLock);
                g_replayMode = true;
                SFS_LOG("[DirCache] Loaded disk snapshot in %llu ms (%u dirs, %u entries) -> REPLAY MODE",
                        static_cast<unsigned long long>(g_loadMs),
                        static_cast<unsigned>(loaded->dirs.size()),
                        static_cast<unsigned>(loaded->totalEntries));
                return InstallKernelbaseHooks();
            }
        } else {
            SFS_LOG("[DirCache] ForceRebuild active -> non-MO2 active scan");
        }

        std::shared_ptr<const DirTable> builtTable;
        std::uint64_t scanMs = 0;
        if (BuildDirectDataDirTable(g_gameDir + L"Data", builtTable, scanMs)) {
            SaveDirCacheToDisk(g_dirCacheFilePath, fp.dirFingerprint, *builtTable);
            AcquireSRWLockExclusive(&g_frozenLock);
            g_frozenTable = builtTable;
            ReleaseSRWLockExclusive(&g_frozenLock);
            g_replayMode = true;
            SFS_LOG("[DirCache] Non-MO2 active scan complete in %llu ms (%u dirs, %u entries, saved in %llu ms) -> REPLAY MODE",
                    static_cast<unsigned long long>(scanMs),
                    static_cast<unsigned>(builtTable->dirs.size()),
                    static_cast<unsigned>(builtTable->totalEntries),
                    static_cast<unsigned long long>(g_saveMs));
            return InstallKernelbaseHooks();
        }
    }

    // 3. Fallback: v1.0 passive record mode (non-MO2 empty scan or vanilla.card missing under USVFS)
    SFS_LOG("[DirCache] Falling back to v1.0 passive RECORD MODE.");
    return InitDirCache(fp.dirFingerprint, forceRebuild);
}

bool FlushDirCacheToDisk(const FingerprintResult* fp) {
    if (fp && fp->unsafeToCache) return false;
    if (g_replayMode || !g_dirty) return false;

    ReentrancyGuard guard;
    DirTable copy;
    AcquireSRWLockShared(&g_recLock);
    if (!g_recTable || g_recTable->dirs.empty()) {
        ReleaseSRWLockShared(&g_recLock);
        return false;
    }
    copy.dirs = g_recTable->dirs;
    copy.totalEntries = 0;
    for (const auto& kv : copy.dirs) {
        copy.totalEntries += static_cast<std::uint32_t>(kv.second.entries.size());
    }
    ReleaseSRWLockShared(&g_recLock);

    // Zero-setup MO2 bootstrap: if vanilla.card doesn't exist yet, generate vanilla.card + mod cards directly!
    if (fp && fp->mo2ModlistLoaded && !fp->detectedMo2Root.empty() && !fp->layers.empty()) {
        std::wstring vanillaCardPath = g_cacheDir + L"\\ModCards\\vanilla.card";
        if (GetFileAttributesW(vanillaCardPath.c_str()) == INVALID_FILE_ATTRIBUTES) {
            if (BootstrapVanillaCardFromRecordedTable(*fp, copy)) {
                g_savedToDisk = true;
                return true;
            }
        }
    }

    bool ok = SaveDirCacheToDisk(g_dirCacheFilePath, g_envFingerprint, copy);
    if (ok) {
        SFS_LOG("[DirCache] Saved disk snapshot in %llu ms (%u dirs, %u entries) -> %s",
                static_cast<unsigned long long>(g_saveMs),
                static_cast<unsigned>(copy.dirs.size()),
                static_cast<unsigned>(copy.totalEntries),
                WideToUtf8(g_dirCacheFilePath).c_str());
    } else {
        SFS_LOG("[DirCache] ERROR: Failed to write disk snapshot to %s", WideToUtf8(g_dirCacheFilePath).c_str());
    }
    return ok;
}

void DeactivateDirCache() {
    g_active.store(false, std::memory_order_release);

    AcquireSRWLockExclusive(&g_frozenLock);
    g_frozenTable.reset();
    ReleaseSRWLockExclusive(&g_frozenLock);

    AcquireSRWLockExclusive(&g_recLock);
    g_recTable.reset();
    ReleaseSRWLockExclusive(&g_recLock);

    AcquireSRWLockExclusive(&g_activeRecLock);
    g_activeRecords.clear();
    ReleaseSRWLockExclusive(&g_activeRecLock);

    SFS_LOG("[DirCache] Deactivated for gameplay (Find hits=%llu, misses=%llu | Attr hits=%llu, misses=%llu).",
            static_cast<unsigned long long>(g_findHits.load()),
            static_cast<unsigned long long>(g_findMisses.load()),
            static_cast<unsigned long long>(g_attrHits.load()),
            static_cast<unsigned long long>(g_attrMisses.load()));
}

DirCacheStats GetDirCacheStats() {
    DirCacheStats s{};
    s.loadedFromDisk = g_replayMode;
    s.savedToDisk    = g_savedToDisk;
    s.findHits       = g_findHits.load();
    s.findMisses     = g_findMisses.load();
    s.attrHits       = g_attrHits.load();
    s.attrMisses     = g_attrMisses.load();
    s.loadMs         = g_loadMs;
    s.saveMs         = g_saveMs;

    AcquireSRWLockShared(&g_frozenLock);
    if (g_frozenTable) {
        s.cachedDirCount   = static_cast<std::uint32_t>(g_frozenTable->dirs.size());
        s.cachedEntryCount = g_frozenTable->totalEntries;
    }
    ReleaseSRWLockShared(&g_frozenLock);

    if (s.cachedDirCount == 0) {
        AcquireSRWLockShared(&g_recLock);
        if (g_recTable) {
            s.cachedDirCount = static_cast<std::uint32_t>(g_recTable->dirs.size());
            std::uint32_t tot = 0;
            for (const auto& kv : g_recTable->dirs) tot += static_cast<std::uint32_t>(kv.second.entries.size());
            s.cachedEntryCount = tot;
        }
        ReleaseSRWLockShared(&g_recLock);
    }
    return s;
}

} // namespace sfs
