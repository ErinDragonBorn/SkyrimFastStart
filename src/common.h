#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <ShlObj.h>

#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace sfs {

struct Config {
    bool                      enableDirCache{ true };
    bool                      enableShaderCache{ true };
    bool                      deepModScan{ false };
    std::vector<std::wstring> deepScanMods;
    bool                      forceRebuild{ false };
    bool         disableDirCacheAtDataLoaded{ true };
    std::wstring cacheDir;  // Empty -> %LOCALAPPDATA%\SkyrimFastStart
    std::wstring logDir;    // Empty -> My Games\Skyrim SE/VR\SKSE; "overwrite" -> Data\SKSE\Plugins
    std::wstring mo2Root;   // Empty -> auto-detected from DLL final path
    int          logLevel{ 1 }; // 0=Off, 1=Info, 2=Verbose
};

inline Config       g_cfg{};
inline std::wstring g_gameDir;        // e.g. F:\SteamLibrary\...\Skyrim Special Edition\ (with trailing \)
inline std::wstring g_gameDirLower;   // e.g. f:\steamlibrary\...\skyrim special edition\ (with trailing \)
inline std::wstring g_dataDirLower;   // e.g. f:\steamlibrary\...\skyrim special edition\data\ (with trailing \)
inline std::wstring g_cacheDir;       // resolved directory for DirCache & ShaderCache (no trailing \)
inline std::wstring g_logPath;
inline std::wstring g_iniPath;
inline std::mutex   g_logMutex;
inline std::uint64_t g_startTickMs{ 0 };
inline HMODULE      g_selfModule{ nullptr };

inline std::uint64_t NowMs() noexcept {
    return GetTickCount64();
}

inline std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<std::size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

inline std::string WideToUtf8(const std::wstring& s) {
    if (s.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<std::size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n, nullptr, nullptr);
    return out;
}

inline wchar_t FastLowerW(wchar_t c) noexcept {
    if (c >= L'A' && c <= L'Z') return static_cast<wchar_t>(c + 32);
    if (c < 128) return c;
    return static_cast<wchar_t>(reinterpret_cast<std::uintptr_t>(CharLowerW(reinterpret_cast<LPWSTR>(static_cast<std::uintptr_t>(c)))));
}

inline std::wstring ToLowerNormalizePath(const wchar_t* raw) {
    if (!raw || !*raw) return {};
    std::wstring s(raw);
    // Strip \\?\ or \??\ prefix
    if (s.size() >= 4 &&
        ((s[0] == L'\\' && s[1] == L'\\' && s[2] == L'?' && s[3] == L'\\') ||
         (s[0] == L'\\' && s[1] == L'?' && s[2] == L'?' && s[3] == L'\\'))) {
        s.erase(0, 4);
    }
    std::wstring out;
    out.reserve(s.size());
    bool prevSlash = false;
    for (wchar_t c : s) {
        if (c == L'/') c = L'\\';
        if (c == L'\\') {
            if (prevSlash && !out.empty()) continue;
            prevSlash = true;
            out.push_back(L'\\');
        } else {
            prevSlash = false;
            out.push_back(FastLowerW(c));
        }
    }
    return out;
}

inline bool EnsureDirectoryTree(const std::wstring& dirPath) {
    if (dirPath.empty()) return false;
    DWORD attr = GetFileAttributesW(dirPath.c_str());
    if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY)) {
        return true;
    }
    std::wstring cur;
    cur.reserve(dirPath.size());
    for (std::size_t i = 0; i < dirPath.size(); ++i) {
        wchar_t c = dirPath[i];
        cur.push_back(c);
        if ((c == L'\\' || c == L'/') && cur.size() > 3) {
            CreateDirectoryW(cur.c_str(), nullptr);
        }
    }
    CreateDirectoryW(dirPath.c_str(), nullptr);
    attr = GetFileAttributesW(dirPath.c_str());
    return (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY));
}

inline bool IsRunningSkyrimVR() noexcept {
    wchar_t exeBuf[MAX_PATH]{};
    DWORD n = GetModuleFileNameW(nullptr, exeBuf, MAX_PATH);
    if (n == 0) return false;
    constexpr const wchar_t kVrExe[] = L"skyrimvr.exe";
    constexpr DWORD kVrLen = 12;
    if (n < kVrLen) return false;
    return _wcsicmp(exeBuf + (n - kVrLen), kVrExe) == 0;
}

inline void InitLogger() {
    g_startTickMs = NowMs();
    std::wstring logDir;
    if (!g_cfg.logDir.empty()) {
        if (_wcsicmp(g_cfg.logDir.c_str(), L"overwrite") == 0) {
            logDir = g_gameDir + L"Data\\SKSE\\Plugins";
        } else {
            logDir = g_cfg.logDir;
        }
    } else {
        PWSTR docsPath = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &docsPath)) && docsPath) {
            const wchar_t* gameSub = IsRunningSkyrimVR()
                ? L"\\My Games\\Skyrim VR\\SKSE"
                : L"\\My Games\\Skyrim Special Edition\\SKSE";
            logDir = std::wstring(docsPath) + gameSub;
            CoTaskMemFree(docsPath);
        }
    }

    if (!logDir.empty()) {
        EnsureDirectoryTree(logDir);
        g_logPath = logDir + L"\\SkyrimFastStart.log";
    } else if (!g_cacheDir.empty()) {
        g_logPath = g_cacheDir + L"\\SkyrimFastStart.log";
    }

    if (!g_logPath.empty()) {
        FILE* f = _wfopen(g_logPath.c_str(), L"wb");
        if (f) {
            const unsigned char bom[3] = { 0xEF, 0xBB, 0xBF };
            std::fwrite(bom, 1, 3, f);
            std::fclose(f);
        }
    }
}

inline void LogMsg(int level, const char* fmt, ...) {
    if (g_cfg.logLevel < level || g_logPath.empty()) return;
    std::lock_guard<std::mutex> lk(g_logMutex);
    FILE* f = _wfopen(g_logPath.c_str(), L"ab");
    if (!f) return;

    SYSTEMTIME st{};
    GetLocalTime(&st);
    const std::uint64_t elapsed = NowMs() - g_startTickMs;
    std::fprintf(f, "[%02u:%02u:%02u.%03u] [%6.2fs] ",
                 st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
                 static_cast<double>(elapsed) / 1000.0);

    va_list ap;
    va_start(ap, fmt);
    std::vfprintf(f, fmt, ap);
    va_end(ap);
    std::fputc('\n', f);
    std::fclose(f);
}

#define SFS_LOG(fmt, ...)   ::sfs::LogMsg(1, fmt, ##__VA_ARGS__)
#define SFS_LOGV(fmt, ...)  ::sfs::LogMsg(2, fmt, ##__VA_ARGS__)

inline std::wstring ResolveDefaultCacheDir() {
    PWSTR localApp = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &localApp)) && localApp) {
        std::wstring out = std::wstring(localApp) + L"\\SkyrimFastStart";
        CoTaskMemFree(localApp);
        return out;
    }
    return g_gameDir + L"SkyrimFastStartCache";
}

inline std::wstring ReadIniValueUtf8(const std::wstring& iniPath, const char* targetSection, const char* targetKey) {
    HANDLE h = CreateFileW(iniPath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return {};
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart <= 0 || sz.QuadPart > 4LL * 1024 * 1024) {
        CloseHandle(h);
        return {};
    }
    std::string raw(static_cast<std::size_t>(sz.QuadPart), '\0');
    DWORD got = 0;
    BOOL ok = ReadFile(h, raw.data(), static_cast<DWORD>(raw.size()), &got, nullptr);
    CloseHandle(h);
    if (!ok || got == 0) return {};
    raw.resize(got);

    // UTF-16LE BOM fallback to Windows API
    if (raw.size() >= 2 &&
        static_cast<unsigned char>(raw[0]) == 0xFF &&
        static_cast<unsigned char>(raw[1]) == 0xFE) {
        wchar_t buf[2048]{};
        DWORD n = GetPrivateProfileStringW(
            Utf8ToWide(targetSection).c_str(),
            Utf8ToWide(targetKey).c_str(),
            L"", buf, 2048, iniPath.c_str());
        return std::wstring(buf, n);
    }

    if (raw.size() >= 3 &&
        static_cast<unsigned char>(raw[0]) == 0xEF &&
        static_cast<unsigned char>(raw[1]) == 0xBB &&
        static_cast<unsigned char>(raw[2]) == 0xBF) {
        raw.erase(0, 3);
    }

    std::string curSection;
    std::size_t pos = 0;
    while (pos < raw.size()) {
        std::size_t nl = raw.find('\n', pos);
        std::string line = (nl == std::string::npos) ? raw.substr(pos) : raw.substr(pos, nl - pos);
        pos = (nl == std::string::npos) ? raw.size() : (nl + 1);
        if (!line.empty() && line.back() == '\r') line.pop_back();

        auto ltrim = [](std::string& s) {
            std::size_t i = 0;
            while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) ++i;
            if (i > 0) s.erase(0, i);
        };
        auto rtrim = [](std::string& s) {
            while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.pop_back();
        };

        ltrim(line);
        rtrim(line);
        if (line.empty() || line[0] == ';' || line[0] == '#') continue;
        if (line.front() == '[' && line.back() == ']') {
            curSection = line.substr(1, line.size() - 2);
            ltrim(curSection);
            rtrim(curSection);
            continue;
        }
        if (_stricmp(curSection.c_str(), targetSection) != 0) continue;
        std::size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string key = line.substr(0, eq);
        rtrim(key);
        if (_stricmp(key.c_str(), targetKey) != 0) continue;
        std::string val = line.substr(eq + 1);
        ltrim(val);
        rtrim(val);
        if (val.empty()) return {};

        int wlen = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, val.data(), static_cast<int>(val.size()), nullptr, 0);
        UINT cp = CP_UTF8;
        DWORD flags = MB_ERR_INVALID_CHARS;
        if (wlen <= 0) {
            cp = CP_ACP;
            flags = 0;
            wlen = MultiByteToWideChar(cp, flags, val.data(), static_cast<int>(val.size()), nullptr, 0);
        }
        if (wlen <= 0) return {};
        std::wstring out(static_cast<std::size_t>(wlen), L'\0');
        MultiByteToWideChar(cp, flags, val.data(), static_cast<int>(val.size()), out.data(), wlen);
        return out;
    }
    return {};
}

inline std::vector<std::wstring> ParseDeepScanModsList(const std::wstring& raw) {
    std::vector<std::wstring> out;
    std::wstring cur;
    auto flush = [&]() {
        std::size_t a = 0;
        while (a < cur.size() && (cur[a] == L' ' || cur[a] == L'\t')) ++a;
        std::size_t b = cur.size();
        while (b > a && (cur[b - 1] == L' ' || cur[b - 1] == L'\t')) --b;
        if (b > a) {
            std::wstring tok;
            tok.reserve(b - a);
            for (std::size_t i = a; i < b; ++i) tok.push_back(FastLowerW(cur[i]));
            out.push_back(std::move(tok));
        }
        cur.clear();
    };
    for (wchar_t c : raw) {
        if (c == L',' || c == L'\xFF0C') {
            flush();
        } else {
            cur.push_back(c);
        }
    }
    flush();
    return out;
}

inline void LoadConfigFromIni(const std::wstring& iniPath) {
    auto readBool = [&](const wchar_t* sec, const wchar_t* key, bool def) -> bool {
        return GetPrivateProfileIntW(sec, key, def ? 1 : 0, iniPath.c_str()) != 0;
    };
    auto readStr = [&](const wchar_t* sec, const wchar_t* key) -> std::wstring {
        wchar_t buf[1024]{};
        DWORD n = GetPrivateProfileStringW(sec, key, L"", buf, 1024, iniPath.c_str());
        std::wstring s(buf, n);
        while (!s.empty() && (s.back() == L' ' || s.back() == L'\t' || s.back() == L'\\' || s.back() == L'/')) {
            s.pop_back();
        }
        return s;
    };

    g_cfg.enableDirCache              = readBool(L"General", L"EnableDirCache", true);
    g_cfg.enableShaderCache           = readBool(L"General", L"EnableShaderCache", true);
    g_cfg.deepModScan                 = readBool(L"General", L"DeepModScan", false);
    g_cfg.deepScanMods                = ParseDeepScanModsList(ReadIniValueUtf8(iniPath, "General", "DeepScanMods"));
    g_cfg.forceRebuild                = readBool(L"General", L"ForceRebuild", false);
    g_cfg.disableDirCacheAtDataLoaded = readBool(L"General", L"DisableDirCacheAtDataLoaded", true);
    g_cfg.logLevel                    = static_cast<int>(GetPrivateProfileIntW(L"General", L"LogLevel", 1, iniPath.c_str()));
    g_cfg.cacheDir                    = readStr(L"Paths", L"CacheDir");
    g_cfg.logDir                      = readStr(L"Paths", L"LogDir");
    g_cfg.mo2Root                     = readStr(L"Paths", L"MO2Root");

    if (g_cfg.cacheDir.empty()) {
        g_cacheDir = ResolveDefaultCacheDir();
    } else {
        g_cacheDir = g_cfg.cacheDir;
    }
    EnsureDirectoryTree(g_cacheDir);
}

inline std::wstring ResolveRealFilePath(const std::wstring& path) {
    if (path.empty()) return path;
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return path;

    wchar_t finalBuf[1024]{};
    DWORD fn = GetFinalPathNameByHandleW(h, finalBuf, 1024, FILE_NAME_NORMALIZED);
    CloseHandle(h);
    if (fn == 0 || fn >= 1024) return path;

    std::wstring realPath(finalBuf, fn);
    if (realPath.rfind(L"\\\\?\\", 0) == 0) {
        realPath.erase(0, 4);
    }
    return realPath;
}

inline bool ResetForceRebuildInIni() {
    if (g_iniPath.empty()) return false;

    HANDLE h = CreateFileW(g_iniPath.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        SFS_LOG("[Config] WARN: Failed to reset ForceRebuild to 0 in %s (err=%lu)",
                WideToUtf8(g_iniPath).c_str(), static_cast<unsigned long>(GetLastError()));
        return false;
    }

    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart <= 0 || sz.QuadPart > 4LL * 1024 * 1024) {
        const DWORD err = GetLastError();
        CloseHandle(h);
        SFS_LOG("[Config] WARN: Failed to reset ForceRebuild to 0 in %s (err=%lu)",
                WideToUtf8(g_iniPath).c_str(), static_cast<unsigned long>(err));
        return false;
    }

    std::string raw(static_cast<std::size_t>(sz.QuadPart), '\0');
    DWORD got = 0;
    if (!ReadFile(h, raw.data(), static_cast<DWORD>(raw.size()), &got, nullptr) || got == 0) {
        const DWORD err = GetLastError();
        CloseHandle(h);
        SFS_LOG("[Config] WARN: Failed to reset ForceRebuild to 0 in %s (err=%lu)",
                WideToUtf8(g_iniPath).c_str(), static_cast<unsigned long>(err));
        return false;
    }
    raw.resize(got);

    // UTF-16LE BOM fallback to Windows API
    if (raw.size() >= 2 &&
        static_cast<unsigned char>(raw[0]) == 0xFF &&
        static_cast<unsigned char>(raw[1]) == 0xFE) {
        CloseHandle(h);
        BOOL ok = WritePrivateProfileStringW(L"General", L"ForceRebuild", L"0", g_iniPath.c_str());
        if (ok) {
            SFS_LOG("[Config] ForceRebuild automatically reset to 0 in %s", WideToUtf8(g_iniPath).c_str());
            return true;
        }
        SFS_LOG("[Config] WARN: Failed to reset ForceRebuild to 0 in %s (err=%lu)",
                WideToUtf8(g_iniPath).c_str(), static_cast<unsigned long>(GetLastError()));
        return false;
    }

    std::string out;
    out.reserve(raw.size() + 4);
    std::size_t pos = 0;
    if (raw.size() >= 3 &&
        static_cast<unsigned char>(raw[0]) == 0xEF &&
        static_cast<unsigned char>(raw[1]) == 0xBB &&
        static_cast<unsigned char>(raw[2]) == 0xBF) {
        out.append(raw, 0, 3);
        pos = 3;
    }

    auto ltrimIdx = [](const std::string& s, std::size_t start, std::size_t end) {
        while (start < end && (s[start] == ' ' || s[start] == '\t')) ++start;
        return start;
    };
    auto rtrimIdx = [](const std::string& s, std::size_t start, std::size_t end) {
        while (end > start && (s[end - 1] == ' ' || s[end - 1] == '\t')) --end;
        return end;
    };

    std::string curSection;
    bool modified = false;

    while (pos < raw.size()) {
        std::size_t nl = raw.find('\n', pos);
        std::size_t lineEnd = (nl == std::string::npos) ? raw.size() : nl;
        std::string_view eol = (nl == std::string::npos) ? std::string_view{} : std::string_view(raw.data() + nl, 1);
        if (lineEnd > pos && raw[lineEnd - 1] == '\r') {
            --lineEnd;
            eol = (nl == std::string::npos) ? std::string_view(raw.data() + lineEnd, 1) : std::string_view(raw.data() + lineEnd, 2);
        }

        std::string line = raw.substr(pos, lineEnd - pos);
        std::size_t tStart = ltrimIdx(line, 0, line.size());
        std::size_t tEnd   = rtrimIdx(line, tStart, line.size());

        bool lineReplaced = false;
        if (tEnd > tStart && line[tStart] != ';' && line[tStart] != '#') {
            if (line[tStart] == '[' && line[tEnd - 1] == ']') {
                std::size_t sStart = ltrimIdx(line, tStart + 1, tEnd - 1);
                std::size_t sEnd   = rtrimIdx(line, sStart, tEnd - 1);
                curSection = line.substr(sStart, sEnd - sStart);
            } else if (_stricmp(curSection.c_str(), "General") == 0) {
                std::size_t eq = line.find('=', tStart);
                if (eq != std::string::npos && eq < tEnd) {
                    std::size_t kEnd = rtrimIdx(line, tStart, eq);
                    std::string key = line.substr(tStart, kEnd - tStart);
                    if (_stricmp(key.c_str(), "ForceRebuild") == 0) {
                        std::size_t valStart = eq + 1;
                        std::size_t commentPos = line.find_first_of(";#", valStart);
                        std::string prefix = line.substr(0, valStart);
                        std::string suffix;
                        if (commentPos != std::string::npos) {
                            std::size_t wsStart = commentPos;
                            while (wsStart > valStart && (line[wsStart - 1] == ' ' || line[wsStart - 1] == '\t')) {
                                --wsStart;
                            }
                            suffix = line.substr(wsStart);
                        }
                        out.append(prefix);
                        out.push_back('0');
                        out.append(suffix);
                        out.append(eol.data(), eol.size());
                        lineReplaced = true;
                        modified = true;
                    }
                }
            }
        }

        if (!lineReplaced) {
            out.append(raw, pos, (nl == std::string::npos ? raw.size() : nl + 1) - pos);
        }

        pos = (nl == std::string::npos) ? raw.size() : (nl + 1);
    }

    bool ok = true;
    if (modified) {
        if (SetFilePointer(h, 0, nullptr, FILE_BEGIN) == INVALID_SET_FILE_POINTER && GetLastError() != NO_ERROR) {
            ok = false;
        } else {
            DWORD written = 0;
            if (!WriteFile(h, out.data(), static_cast<DWORD>(out.size()), &written, nullptr) || written != out.size()) {
                ok = false;
            } else if (!SetEndOfFile(h) || !FlushFileBuffers(h)) {
                ok = false;
            }
        }
    }

    const DWORD err = ok ? 0 : GetLastError();
    CloseHandle(h);

    if (ok) {
        SFS_LOG("[Config] ForceRebuild automatically reset to 0 in %s", WideToUtf8(g_iniPath).c_str());
        return true;
    }
    SFS_LOG("[Config] WARN: Failed to reset ForceRebuild to 0 in %s (err=%lu)",
            WideToUtf8(g_iniPath).c_str(), static_cast<unsigned long>(err));
    return false;
}

inline void InitPaths(HMODULE selfMod) {
    g_selfModule = selfMod;
    wchar_t exeBuf[MAX_PATH]{};
    DWORD n = GetModuleFileNameW(nullptr, exeBuf, MAX_PATH);
    std::wstring exePath(exeBuf, n);
    auto slash = exePath.find_last_of(L"\\/");
    if (slash != std::wstring::npos) {
        g_gameDir = exePath.substr(0, slash + 1);
    }
    g_gameDirLower = ToLowerNormalizePath(g_gameDir.c_str());
    g_dataDirLower = ToLowerNormalizePath((g_gameDir + L"Data\\").c_str());

    // Look for SkyrimFastStart.ini next to our DLL
    std::wstring iniPath;
    if (selfMod) {
        wchar_t dllBuf[MAX_PATH]{};
        DWORD dn = GetModuleFileNameW(selfMod, dllBuf, MAX_PATH);
        std::wstring dllPath(dllBuf, dn);
        auto dot = dllPath.find_last_of(L'.');
        if (dot != std::wstring::npos) {
            iniPath = dllPath.substr(0, dot) + L".ini";
        }
    }
    if (iniPath.empty()) {
        iniPath = g_gameDir + L"Data\\SKSE\\Plugins\\SkyrimFastStart.ini";
    }
    g_iniPath = ResolveRealFilePath(iniPath);
    LoadConfigFromIni(iniPath);
    InitLogger();
}

} // namespace sfs
