#include "shader_cache.h"
#include "common.h"

#include <d3dcommon.h>
#include <d3dcompiler.h>
#include <MinHook.h>

#include <atomic>
#include <cstring>
#include <vector>

namespace sfs {

namespace {

using FnD3DCompile = HRESULT(WINAPI*)(
    LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*,
    LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);

using FnD3DCompileFromFile = HRESULT(WINAPI*)(
    LPCWSTR, const D3D_SHADER_MACRO*, ID3DInclude*,
    LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);

using FnD3DCreateBlob = HRESULT(WINAPI*)(SIZE_T, ID3DBlob**);

FnD3DCompile         oD3DCompile         = nullptr;
FnD3DCompileFromFile oD3DCompileFromFile = nullptr;
FnD3DCreateBlob      pD3DCreateBlob      = nullptr;

Hash128      g_shaderTreeFp{};
std::wstring g_shaderCacheRoot;
bool         g_forceRebuild{ false };
FILETIME     g_sessionStartFt{};
bool         g_initialized{ false };

std::atomic<std::uint64_t> g_hits{ 0 };
std::atomic<std::uint64_t> g_misses{ 0 };
std::atomic<std::uint64_t> g_savedBytes{ 0 };
std::atomic<std::uint64_t> g_compileMissMs{ 0 };
std::atomic<std::uint64_t> g_cacheHitMs{ 0 };

thread_local bool t_inCompileHook = false;

struct CompileGuard {
    bool prev;
    CompileGuard() noexcept : prev(t_inCompileHook) { t_inCompileHook = true; }
    ~CompileGuard() noexcept { t_inCompileHook = prev; }
};

bool IsValidDxbcBlob(const void* data, std::size_t size) noexcept {
    if (!data || size < 32) return false;
    const auto* b = static_cast<const std::uint8_t*>(data);
    if (b[0] != 'D' || b[1] != 'X' || b[2] != 'B' || b[3] != 'C') return false;
    std::uint32_t declaredSize = 0;
    std::memcpy(&declaredSize, b + 24, 4);
    return declaredSize == static_cast<std::uint32_t>(size);
}

std::wstring BuildCacheFilePath(const Hash128& key) {
    std::wstring hex = key.ToWHex();
    std::wstring sub = g_shaderCacheRoot + L"\\" + hex.substr(0, 2);
    return sub + L"\\" + hex + L".dxbc";
}

bool TryReadCachedBlob(const std::wstring& filePath, ID3DBlob** ppCode) {
    HANDLE h = CreateFileW(filePath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;

    if (g_forceRebuild) {
        FILETIME ftWrite{};
        if (!GetFileTime(h, nullptr, nullptr, &ftWrite) || CompareFileTime(&ftWrite, &g_sessionStartFt) < 0) {
            CloseHandle(h);
            return false;
        }
    }

    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart < 32 || sz.QuadPart > 64LL * 1024 * 1024) {
        CloseHandle(h);
        DeleteFileW(filePath.c_str());
        return false;
    }

    const std::size_t len = static_cast<std::size_t>(sz.QuadPart);
    ID3DBlob* blob = nullptr;
    if (FAILED(pD3DCreateBlob(len, &blob)) || !blob) {
        CloseHandle(h);
        return false;
    }

    DWORD got = 0;
    BOOL ok = ReadFile(h, blob->GetBufferPointer(), static_cast<DWORD>(len), &got, nullptr);
    CloseHandle(h);

    if (!ok || got != len || !IsValidDxbcBlob(blob->GetBufferPointer(), len)) {
        blob->Release();
        DeleteFileW(filePath.c_str());
        return false;
    }

    *ppCode = blob;
    return true;
}

void WriteCachedBlobAtomic(const std::wstring& filePath, const void* data, std::size_t len) {
    if (!IsValidDxbcBlob(data, len)) return;
    auto slash = filePath.find_last_of(L'\\');
    if (slash != std::wstring::npos) {
        CreateDirectoryW(filePath.substr(0, slash).c_str(), nullptr);
    }

    wchar_t suffix[32]{};
    std::swprintf(suffix, 32, L".%lu.tmp", static_cast<unsigned long>(GetCurrentThreadId()));
    std::wstring tmpPath = filePath + suffix;

    HANDLE h = CreateFileW(tmpPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;

    DWORD written = 0;
    BOOL ok = WriteFile(h, data, static_cast<DWORD>(len), &written, nullptr);
    CloseHandle(h);

    if (!ok || written != len || !MoveFileExW(tmpPath.c_str(), filePath.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(tmpPath.c_str());
        return;
    }
    g_savedBytes.fetch_add(len, std::memory_order_relaxed);
}

void HashCommonCompileParams(
    Hasher128&              h,
    const D3D_SHADER_MACRO* pDefines,
    LPCSTR                  pEntrypoint,
    LPCSTR                  pTarget,
    UINT                    Flags1,
    UINT                    Flags2,
    bool                    hasInclude)
{
    h.UpdatePod(g_shaderTreeFp.hi);
    h.UpdatePod(g_shaderTreeFp.lo);
    h.UpdateSep(0x10);
    h.UpdateStr(pEntrypoint);
    h.UpdateStr(pTarget);
    h.UpdatePod(Flags1);
    h.UpdatePod(Flags2);
    const std::uint8_t incFlag = hasInclude ? 1 : 0;
    h.UpdatePod(incFlag);
    h.UpdateSep(0x20);
    if (pDefines) {
        for (const D3D_SHADER_MACRO* m = pDefines; m->Name != nullptr; ++m) {
            h.UpdateStr(m->Name);
            h.UpdateStr(m->Definition);
        }
    }
    h.UpdateSep(0x30);
}

bool ReadFileToVector(LPCWSTR path, std::vector<std::uint8_t>& out) {
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart <= 0 || sz.QuadPart > 32LL * 1024 * 1024) {
        CloseHandle(h);
        return false;
    }
    out.resize(static_cast<std::size_t>(sz.QuadPart));
    DWORD got = 0;
    BOOL ok = ReadFile(h, out.data(), static_cast<DWORD>(out.size()), &got, nullptr);
    CloseHandle(h);
    if (!ok || got != out.size()) {
        out.clear();
        return false;
    }
    return true;
}

HRESULT WINAPI hkD3DCompile(
    LPCVOID                 pSrcData,
    SIZE_T                  SrcDataSize,
    LPCSTR                  pSourceName,
    const D3D_SHADER_MACRO* pDefines,
    ID3DInclude*            pInclude,
    LPCSTR                  pEntrypoint,
    LPCSTR                  pTarget,
    UINT                    Flags1,
    UINT                    Flags2,
    ID3DBlob**              ppCode,
    ID3DBlob**              ppErrorMsgs)
{
    if (t_inCompileHook || !pSrcData || SrcDataSize == 0 || !ppCode || !pD3DCreateBlob) {
        return oD3DCompile(pSrcData, SrcDataSize, pSourceName, pDefines, pInclude, pEntrypoint, pTarget, Flags1, Flags2, ppCode, ppErrorMsgs);
    }

    CompileGuard guard;

    Hasher128 h;
    const std::uint8_t kind = 1;
    h.UpdatePod(kind);
    if (pSourceName) {
        std::wstring normSrc = ToLowerNormalizePath(Utf8ToWide(pSourceName).c_str());
        h.UpdateWStr(normSrc);
    }
    HashCommonCompileParams(h, pDefines, pEntrypoint, pTarget, Flags1, Flags2, pInclude != nullptr);
    h.Update(pSrcData, SrcDataSize);
    const Hash128 key = h.Final();
    const std::wstring cachePath = BuildCacheFilePath(key);

    {
        const std::uint64_t t0 = NowMs();
        if (TryReadCachedBlob(cachePath, ppCode)) {
            if (ppErrorMsgs) *ppErrorMsgs = nullptr;
            g_hits.fetch_add(1, std::memory_order_relaxed);
            g_cacheHitMs.fetch_add(NowMs() - t0, std::memory_order_relaxed);
            SFS_LOGV("[ShaderCache] HIT  D3DCompile (%s | %s | %s)",
                     pSourceName ? pSourceName : "<mem>",
                     pEntrypoint ? pEntrypoint : "",
                     pTarget ? pTarget : "");
            return S_OK;
        }
    }

    const std::uint64_t t0 = NowMs();
    HRESULT hr = oD3DCompile(pSrcData, SrcDataSize, pSourceName, pDefines, pInclude, pEntrypoint, pTarget, Flags1, Flags2, ppCode, ppErrorMsgs);
    const std::uint64_t dt = NowMs() - t0;

    g_misses.fetch_add(1, std::memory_order_relaxed);
    g_compileMissMs.fetch_add(dt, std::memory_order_relaxed);

    if (SUCCEEDED(hr) && *ppCode) {
        WriteCachedBlobAtomic(cachePath, (*ppCode)->GetBufferPointer(), (*ppCode)->GetBufferSize());
        if (dt >= 100) {
            SFS_LOG("[ShaderCache] MISS+SAVED D3DCompile (%llu ms): %s (%s / %s)",
                    static_cast<unsigned long long>(dt),
                    pSourceName ? pSourceName : "<mem>",
                    pEntrypoint ? pEntrypoint : "",
                    pTarget ? pTarget : "");
        }
    }
    return hr;
}

HRESULT WINAPI hkD3DCompileFromFile(
    LPCWSTR                 pFileName,
    const D3D_SHADER_MACRO* pDefines,
    ID3DInclude*            pInclude,
    LPCSTR                  pEntrypoint,
    LPCSTR                  pTarget,
    UINT                    Flags1,
    UINT                    Flags2,
    ID3DBlob**              ppCode,
    ID3DBlob**              ppErrorMsgs)
{
    if (t_inCompileHook || !pFileName || !ppCode || !pD3DCreateBlob) {
        return oD3DCompileFromFile(pFileName, pDefines, pInclude, pEntrypoint, pTarget, Flags1, Flags2, ppCode, ppErrorMsgs);
    }

    CompileGuard guard;

    std::vector<std::uint8_t> srcBytes;
    if (!ReadFileToVector(pFileName, srcBytes)) {
        return oD3DCompileFromFile(pFileName, pDefines, pInclude, pEntrypoint, pTarget, Flags1, Flags2, ppCode, ppErrorMsgs);
    }

    Hasher128 h;
    const std::uint8_t kind = 2;
    h.UpdatePod(kind);
    h.UpdateWStr(ToLowerNormalizePath(pFileName));
    HashCommonCompileParams(h, pDefines, pEntrypoint, pTarget, Flags1, Flags2, pInclude != nullptr);
    h.Update(srcBytes.data(), srcBytes.size());
    const Hash128 key = h.Final();
    const std::wstring cachePath = BuildCacheFilePath(key);

    {
        const std::uint64_t t0 = NowMs();
        if (TryReadCachedBlob(cachePath, ppCode)) {
            if (ppErrorMsgs) *ppErrorMsgs = nullptr;
            g_hits.fetch_add(1, std::memory_order_relaxed);
            g_cacheHitMs.fetch_add(NowMs() - t0, std::memory_order_relaxed);
            SFS_LOGV("[ShaderCache] HIT  D3DCompileFromFile (%s | %s | %s)",
                     WideToUtf8(pFileName).c_str(),
                     pEntrypoint ? pEntrypoint : "",
                     pTarget ? pTarget : "");
            return S_OK;
        }
    }

    const std::uint64_t t0 = NowMs();
    HRESULT hr = oD3DCompileFromFile(pFileName, pDefines, pInclude, pEntrypoint, pTarget, Flags1, Flags2, ppCode, ppErrorMsgs);
    const std::uint64_t dt = NowMs() - t0;

    g_misses.fetch_add(1, std::memory_order_relaxed);
    g_compileMissMs.fetch_add(dt, std::memory_order_relaxed);

    if (SUCCEEDED(hr) && *ppCode) {
        WriteCachedBlobAtomic(cachePath, (*ppCode)->GetBufferPointer(), (*ppCode)->GetBufferSize());
        if (dt >= 100) {
            SFS_LOG("[ShaderCache] MISS+SAVED D3DCompileFromFile (%llu ms): %s (%s / %s)",
                    static_cast<unsigned long long>(dt),
                    WideToUtf8(pFileName).c_str(),
                    pEntrypoint ? pEntrypoint : "",
                    pTarget ? pTarget : "");
        }
    }
    return hr;
}

} // namespace

bool InitShaderCache(const Hash128& shaderTreeFingerprint, bool forceRebuild) {
    if (g_initialized) return true;

    g_shaderTreeFp    = shaderTreeFingerprint;
    g_forceRebuild    = forceRebuild;
    GetSystemTimeAsFileTime(&g_sessionStartFt);
    g_shaderCacheRoot = g_cacheDir + L"\\ShaderCache";
    EnsureDirectoryTree(g_shaderCacheRoot);

    HMODULE hComp = GetModuleHandleW(L"d3dcompiler_47.dll");
    if (!hComp) {
        hComp = LoadLibraryW(L"d3dcompiler_47.dll");
    }
    if (!hComp) {
        SFS_LOG("[ShaderCache] d3dcompiler_47.dll not available, skipping shader cache.");
        return false;
    }

    pD3DCreateBlob = reinterpret_cast<FnD3DCreateBlob>(GetProcAddress(hComp, "D3DCreateBlob"));
    void* fnCompile         = reinterpret_cast<void*>(GetProcAddress(hComp, "D3DCompile"));
    void* fnCompileFromFile = reinterpret_cast<void*>(GetProcAddress(hComp, "D3DCompileFromFile"));

    if (!pD3DCreateBlob || !fnCompile || !fnCompileFromFile) {
        SFS_LOG("[ShaderCache] ERROR: Missing d3dcompiler_47 exports.");
        return false;
    }

    bool ok = true;
    auto hook = [&](const char* name, void* target, void* detour, void** orig) {
        MH_STATUS st = MH_CreateHook(target, detour, orig);
        if (st != MH_OK && st != MH_ERROR_ALREADY_CREATED) {
            SFS_LOG("[ShaderCache] ERROR: MH_CreateHook(%s) failed (%d).", name, static_cast<int>(st));
            ok = false;
            return;
        }
        st = MH_EnableHook(target);
        if (st != MH_OK && st != MH_ERROR_ENABLED) {
            SFS_LOG("[ShaderCache] ERROR: MH_EnableHook(%s) failed (%d).", name, static_cast<int>(st));
            ok = false;
        }
    };

    hook("D3DCompile",         fnCompile,         reinterpret_cast<void*>(&hkD3DCompile),         reinterpret_cast<void**>(&oD3DCompile));
    hook("D3DCompileFromFile", fnCompileFromFile, reinterpret_cast<void*>(&hkD3DCompileFromFile), reinterpret_cast<void**>(&oD3DCompileFromFile));

    if (ok) {
        g_initialized = true;
        SFS_LOG("[ShaderCache] Hooks installed on d3dcompiler_47.dll (fp=%s, dir=%s).",
                g_shaderTreeFp.ToHex().c_str(),
                WideToUtf8(g_shaderCacheRoot).c_str());
    }
    return ok;
}

ShaderCacheStats GetShaderCacheStats() {
    ShaderCacheStats s{};
    s.hits          = g_hits.load();
    s.misses        = g_misses.load();
    s.savedBytes    = g_savedBytes.load();
    s.compileMissMs = g_compileMissMs.load();
    s.cacheHitMs    = g_cacheHitMs.load();
    return s;
}

void LogShaderCacheSummary() {
    auto s = GetShaderCacheStats();
    SFS_LOG("[ShaderCache] Summary: hits=%llu (%llu ms), misses=%llu (%llu ms), saved=%llu KB",
            static_cast<unsigned long long>(s.hits),
            static_cast<unsigned long long>(s.cacheHitMs),
            static_cast<unsigned long long>(s.misses),
            static_cast<unsigned long long>(s.compileMissMs),
            static_cast<unsigned long long>(s.savedBytes / 1024));
}

} // namespace sfs
