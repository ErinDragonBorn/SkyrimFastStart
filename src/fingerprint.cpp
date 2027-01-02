#include "fingerprint.h"
#include "common.h"
#include "dir_table.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <thread>
#include <vector>

namespace sfs {

namespace {

std::wstring TrimTrailingSlashes(std::wstring s) {
    while (!s.empty() && (s.back() == L'\\' || s.back() == L'/' || s.back() == L' ' || s.back() == L'\t')) {
        s.pop_back();
    }
    return s;
}

std::wstring NormalizeDirPath(std::wstring s) {
    for (wchar_t& c : s) {
        if (c == L'/') c = L'\\';
    }
    // Collapse duplicate backslashes except leading \\?
    std::wstring out;
    out.reserve(s.size());
    bool prevSlash = false;
    for (wchar_t c : s) {
        if (c == L'\\') {
            if (prevSlash && !out.empty()) continue;
            prevSlash = true;
            out.push_back(L'\\');
        } else {
            prevSlash = false;
            out.push_back(c);
        }
    }
    return TrimTrailingSlashes(std::move(out));
}

// Decodes Qt @ByteArray(...) escape sequences such as \xe6\x95\xb4\xe5\x90\x88 (UTF-8),
// optional surrounding double quotes, \" and double-backslash escaping inside ModOrganizer.ini.
std::wstring DecodeQtIniValue(std::string val) {
    while (!val.empty() && (val.front() == ' ' || val.front() == '\t')) val.erase(val.begin());
    while (!val.empty() && (val.back() == ' ' || val.back() == '\t')) val.pop_back();

    const std::string prefix = "@ByteArray(";
    if (val.size() >= 2 && val.front() == '"' && val.back() == '"') {
        val = val.substr(1, val.size() - 2);
    }
    if (val.rfind(prefix, 0) == 0 && !val.empty() && val.back() == ')') {
        val = val.substr(prefix.size(), val.size() - prefix.size() - 1);
    }
    if (val.size() >= 2 && val.front() == '"' && val.back() == '"') {
        val = val.substr(1, val.size() - 2);
    }
    std::string bytes;
    bytes.reserve(val.size());
    for (std::size_t i = 0; i < val.size(); ++i) {
        if (val[i] == '\\' && i + 1 < val.size()) {
            if (val[i + 1] == 'x' && i + 3 < val.size()) {
                auto hexVal = [](char c) -> int {
                    if (c >= '0' && c <= '9') return c - '0';
                    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
                    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
                    return -1;
                };
                int hi = hexVal(val[i + 2]);
                int lo = hexVal(val[i + 3]);
                if (hi >= 0 && lo >= 0) {
                    bytes.push_back(static_cast<char>((hi << 4) | lo));
                    i += 3;
                    continue;
                }
            } else if (val[i + 1] == '\\') {
                bytes.push_back('\\');
                ++i;
                continue;
            } else if (val[i + 1] == '"') {
                bytes.push_back('"');
                ++i;
                continue;
            }
        }
        bytes.push_back(val[i]);
    }
    return Utf8ToWide(bytes);
}

std::wstring ExpandBaseDirToken(std::wstring val, const std::wstring& baseDir) {
    const std::wstring token = L"%BASE_DIR%";
    std::size_t pos = 0;
    while ((pos = val.find(token, pos)) != std::wstring::npos) {
        val.replace(pos, token.size(), baseDir);
        pos += baseDir.size();
    }
    return NormalizeDirPath(std::move(val));
}

struct Mo2IniInfo {
    std::wstring iniPath;
    std::wstring rootDir;
    std::wstring baseDir;
    std::wstring modsDir;
    std::wstring overwriteDir;
    std::wstring profilesDir;
    std::wstring selectedProfile;
    std::wstring gamePath;
};

bool ParseMo2IniSettings(const std::wstring& iniPath, Mo2IniInfo& out) {
    std::ifstream ifs(iniPath, std::ios::binary);
    if (!ifs) return false;

    out = Mo2IniInfo{};
    out.iniPath = iniPath;
    auto slash = iniPath.find_last_of(L"\\/");
    out.rootDir = (slash != std::wstring::npos) ? iniPath.substr(0, slash) : L"";

    std::string rawBaseDir;
    std::string rawModsDir;
    std::string rawOverwriteDir;
    std::string rawProfilesDir;
    std::string rawProfile;
    std::string rawGamePath;

    std::string section;
    std::string line;
    while (std::getline(ifs, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == ';' || line[0] == '#') continue;
        if (line.front() == '[' && line.back() == ']') {
            section = line.substr(1, line.size() - 2);
            continue;
        }
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string key = line.substr(0, eq);
        std::string val = line.substr(eq + 1);

        // selected_profile and gamePath live in [General] in MO2; directory overrides live in [Settings]
        if (section == "General" && key == "selected_profile") {
            rawProfile = val;
        } else if (section == "General" && key == "gamePath") {
            rawGamePath = val;
        } else if (section == "Settings") {
            if (key == "base_directory")           rawBaseDir = val;
            else if (key == "mod_directory")       rawModsDir = val;
            else if (key == "overwrite_directory") rawOverwriteDir = val;
            else if (key == "profiles_directory")  rawProfilesDir = val;
        } else if (key == "selected_profile" && rawProfile.empty()) {
            rawProfile = val;
        }
    }

    out.baseDir = rawBaseDir.empty()
        ? out.rootDir
        : NormalizeDirPath(DecodeQtIniValue(rawBaseDir));
    if (out.baseDir.empty()) {
        out.baseDir = out.rootDir;
    }

    out.modsDir = rawModsDir.empty()
        ? (out.baseDir + L"\\mods")
        : ExpandBaseDirToken(DecodeQtIniValue(rawModsDir), out.baseDir);

    out.overwriteDir = rawOverwriteDir.empty()
        ? (out.baseDir + L"\\overwrite")
        : ExpandBaseDirToken(DecodeQtIniValue(rawOverwriteDir), out.baseDir);

    out.profilesDir = rawProfilesDir.empty()
        ? (out.baseDir + L"\\profiles")
        : ExpandBaseDirToken(DecodeQtIniValue(rawProfilesDir), out.baseDir);

    out.selectedProfile = DecodeQtIniValue(rawProfile);
    if (!rawGamePath.empty()) {
        out.gamePath = NormalizeDirPath(DecodeQtIniValue(rawGamePath));
    }
    return true;
}

std::wstring GetSelfModuleRealPath() {
    if (!g_selfModule) return {};

    wchar_t dllPath[MAX_PATH]{};
    DWORD n = GetModuleFileNameW(g_selfModule, dllPath, MAX_PATH);
    if (n == 0) return {};

    HANDLE h = CreateFileW(dllPath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return {};

    wchar_t finalBuf[1024]{};
    DWORD fn = GetFinalPathNameByHandleW(h, finalBuf, 1024, FILE_NAME_NORMALIZED);
    CloseHandle(h);
    if (fn == 0 || fn >= 1024) return {};

    std::wstring realPath(finalBuf, fn);
    if (realPath.rfind(L"\\\\?\\", 0) == 0) {
        realPath.erase(0, 4);
    }
    return realPath;
}

bool IsPathUnderPrefix(const std::wstring& path, const std::wstring& dirPrefix) {
    if (path.empty() || dirPrefix.empty()) return false;
    std::wstring lp = ToLowerNormalizePath(path.c_str());
    std::wstring ld = ToLowerNormalizePath(dirPrefix.c_str());
    if (!ld.empty() && ld.back() != L'\\') ld.push_back(L'\\');
    return lp.size() > ld.size() && lp.compare(0, ld.size(), ld) == 0;
}

bool PathsEqualNormalized(const std::wstring& a, const std::wstring& b) {
    if (a.empty() || b.empty()) return false;
    std::wstring na = TrimTrailingSlashes(ToLowerNormalizePath(a.c_str()));
    std::wstring nb = TrimTrailingSlashes(ToLowerNormalizePath(b.c_str()));
    return !na.empty() && na == nb;
}

// 4-tier MO2 instance discovery:
// 1.   Explicit MO2Root from SkyrimFastStart.ini
// 2.   Walk up from DLL's real path (portable MO2)
// 2.5. Locate ModOrganizer.ini relative to loaded usvfs_x64.dll (portable MO2 with split mods drive)
// 3.   Scan %LOCALAPPDATA%\ModOrganizer\*\ModOrganizer.ini (global MO2 instances)
bool DetectMo2Instance(Mo2IniInfo& outInfo) {
    if (!g_cfg.mo2Root.empty()) {
        std::wstring ini = TrimTrailingSlashes(g_cfg.mo2Root) + L"\\ModOrganizer.ini";
        if (ParseMo2IniSettings(ini, outInfo)) {
            return true;
        }
    }

    const std::wstring selfReal = GetSelfModuleRealPath();
    if (!selfReal.empty()) {
        // Tier 2: portable instance walk-up
        std::wstring cur = selfReal;
        for (int i = 0; i < 8; ++i) {
            auto pos = cur.find_last_of(L"\\/");
            if (pos == std::wstring::npos) break;
            cur.resize(pos);
            std::wstring candidate = cur + L"\\ModOrganizer.ini";
            if (GetFileAttributesW(candidate.c_str()) != INVALID_FILE_ATTRIBUTES) {
                if (ParseMo2IniSettings(candidate, outInfo)) {
                    return true;
                }
            }
        }
    }

    // Tier 2.5: locate ModOrganizer.ini next to loaded usvfs_x64.dll (or its parent directory)
    if (HMODULE hUsvfs = GetModuleHandleW(L"usvfs_x64.dll")) {
        wchar_t usvfsBuf[MAX_PATH]{};
        DWORD un = GetModuleFileNameW(hUsvfs, usvfsBuf, MAX_PATH);
        if (un > 0 && un < MAX_PATH) {
            std::wstring cur(usvfsBuf, un);
            for (int i = 0; i < 2; ++i) {
                auto pos = cur.find_last_of(L"\\/");
                if (pos == std::wstring::npos) break;
                cur.resize(pos);
                std::wstring candidate = cur + L"\\ModOrganizer.ini";
                Mo2IniInfo cand{};
                if (ParseMo2IniSettings(candidate, cand)) {
                    const bool matchSelf = !selfReal.empty() &&
                        (IsPathUnderPrefix(selfReal, cand.modsDir) || IsPathUnderPrefix(selfReal, cand.overwriteDir));
                    const bool matchGame = PathsEqualNormalized(cand.gamePath, g_gameDir);
                    if (matchSelf || matchGame) {
                        outInfo = std::move(cand);
                        return true;
                    }
                }
            }
        }
    }

    // Tier 3: global MO2 instances under %LOCALAPPDATA%\ModOrganizer\*
    PWSTR localApp = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &localApp)) && localApp) {
        std::wstring moRoot = std::wstring(localApp) + L"\\ModOrganizer";
        CoTaskMemFree(localApp);

        std::wstring pat = moRoot + L"\\*";
        WIN32_FIND_DATAW fd{};
        HANDLE fh = FindFirstFileExW(pat.c_str(), FindExInfoBasic, &fd, FindExSearchLimitToDirectories, nullptr, 0);
        if (fh != INVALID_HANDLE_VALUE) {
            Mo2IniInfo gameFallback{};
            bool hasGameFallback = false;
            do {
                if (fd.cFileName[0] == L'.' &&
                    (fd.cFileName[1] == L'\0' || (fd.cFileName[1] == L'.' && fd.cFileName[2] == L'\0'))) {
                    continue;
                }
                if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
                std::wstring ini = moRoot + L"\\" + fd.cFileName + L"\\ModOrganizer.ini";
                Mo2IniInfo cand{};
                if (ParseMo2IniSettings(ini, cand)) {
                    if (!selfReal.empty() &&
                        (IsPathUnderPrefix(selfReal, cand.modsDir) ||
                         IsPathUnderPrefix(selfReal, cand.overwriteDir))) {
                        outInfo = std::move(cand);
                        FindClose(fh);
                        return true;
                    }
                    if (!hasGameFallback && PathsEqualNormalized(cand.gamePath, g_gameDir)) {
                        gameFallback = std::move(cand);
                        hasGameFallback = true;
                    }
                }
            } while (FindNextFileW(fh, &fd));
            FindClose(fh);
            if (hasGameFallback) {
                outInfo = std::move(gameFallback);
                return true;
            }
        }
    }

    return false;
}

bool HashFileStat(Hasher128& h, const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) {
        h.UpdateWStr(path);
        h.UpdatePod(fad.dwFileAttributes);
        h.UpdatePod(fad.ftLastWriteTime.dwLowDateTime);
        h.UpdatePod(fad.ftLastWriteTime.dwHighDateTime);
        h.UpdatePod(fad.nFileSizeLow);
        h.UpdatePod(fad.nFileSizeHigh);
        return true;
    }
    return false;
}

bool IsIgnoredInterfaceRuntimeFile(const std::wstring& name) noexcept {
    static constexpr const wchar_t* kIgnoredExts[] = {
        L".json", L".ini", L".cfg", L".txt", L".log", L".bak", L".tmp"
    };
    const auto dot = name.find_last_of(L'.');
    if (dot == std::wstring::npos) return false;
    const wchar_t* ext = name.c_str() + dot;
    for (const wchar_t* ig : kIgnoredExts) {
        if (_wcsicmp(ext, ig) == 0) return true;
    }
    return false;
}

void HashDirRecursiveStats(Hasher128& h, const std::wstring& dir, int maxDepth, std::uint32_t& fileCount, bool ignoreRuntimeConfigs = false) {
    if (maxDepth < 0) return;
    std::wstring pat = dir + L"\\*";
    WIN32_FIND_DATAW fd{};
    HANDLE fh = FindFirstFileExW(pat.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (fh == INVALID_HANDLE_VALUE) return;

    struct Entry {
        std::wstring name;
        DWORD        attrs;
        FILETIME     mtime;
        DWORD        szLo;
        DWORD        szHi;
    };
    std::vector<Entry> entries;
    do {
        if (fd.cFileName[0] == L'.' &&
            (fd.cFileName[1] == L'\0' || (fd.cFileName[1] == L'.' && fd.cFileName[2] == L'\0'))) {
            continue;
        }
        entries.push_back(Entry{ fd.cFileName, fd.dwFileAttributes, fd.ftLastWriteTime, fd.nFileSizeLow, fd.nFileSizeHigh });
    } while (FindNextFileW(fh, &fd));
    FindClose(fh);

    std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) {
        return _wcsicmp(a.name.c_str(), b.name.c_str()) < 0;
    });

    for (const auto& e : entries) {
        if (e.attrs & FILE_ATTRIBUTE_DIRECTORY) {
            h.UpdateWStr(e.name);
            h.UpdatePod(e.attrs);
            if (!ignoreRuntimeConfigs) {
                h.UpdatePod(e.mtime.dwLowDateTime);
                h.UpdatePod(e.mtime.dwHighDateTime);
                h.UpdatePod(e.szLo);
                h.UpdatePod(e.szHi);
            }
            HashDirRecursiveStats(h, dir + L"\\" + e.name, maxDepth - 1, fileCount, ignoreRuntimeConfigs);
        } else {
            if (ignoreRuntimeConfigs && IsIgnoredInterfaceRuntimeFile(e.name)) {
                continue;
            }
            h.UpdateWStr(e.name);
            h.UpdatePod(e.attrs);
            h.UpdatePod(e.mtime.dwLowDateTime);
            h.UpdatePod(e.mtime.dwHighDateTime);
            h.UpdatePod(e.szLo);
            h.UpdatePod(e.szHi);
            ++fileCount;
        }
    }
}

bool ReadWholeFileBytes(const std::wstring& path, std::vector<std::uint8_t>& out) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart < 0 || sz.QuadPart > 64 * 1024 * 1024) {
        CloseHandle(h);
        return false;
    }
    out.resize(static_cast<std::size_t>(sz.QuadPart));
    DWORD read = 0;
    BOOL ok = (out.empty()) ? TRUE : ReadFile(h, out.data(), static_cast<DWORD>(out.size()), &read, nullptr);
    CloseHandle(h);
    if (!ok || read != out.size()) {
        out.clear();
        return false;
    }
    return true;
}

bool HashFileContent(Hasher128& h, const std::wstring& path) {
    std::vector<std::uint8_t> bytes;
    if (!ReadWholeFileBytes(path, bytes)) {
        return false;
    }
    h.UpdateWStr(path);
    const std::uint64_t sz = static_cast<std::uint64_t>(bytes.size());
    h.UpdatePod(sz);
    if (!bytes.empty()) {
        h.Update(bytes.data(), bytes.size());
    }
    return true;
}

bool ShouldAutoDeepScanMod(const std::wstring& modName) {
    std::wstring lower;
    lower.reserve(modName.size());
    for (wchar_t c : modName) lower.push_back(FastLowerW(c));

    static constexpr const wchar_t* kOutputKeywords[] = {
        L"output",
        L"bodyslide",
        L"nemesis",
        L"pandora",
        L"fnis",
        L"synthesis",
        L"dyndolod",
        L"xlodgen"
    };
    for (const wchar_t* kw : kOutputKeywords) {
        if (lower.find(kw) != std::wstring::npos) {
            return true;
        }
    }
    for (const auto& custom : g_cfg.deepScanMods) {
        if (!custom.empty() && lower.find(custom) != std::wstring::npos) {
            return true;
        }
    }
    return false;
}

Hash128 ComputeSingleModLayerFp(const std::wstring& modPath, bool recursiveAssets, int maxDepth = 6) {
    Hasher128 h;
    const std::uint32_t kLayerFpVer = (recursiveAssets && maxDepth > 6) ? 3u : 2u;
    h.UpdatePod(kLayerFpVer);
    HashFileStat(h, modPath);
    HashFileStat(h, modPath + L"\\meta.ini");
    std::uint32_t dummyCount = 0;
    for (const wchar_t* r : kAssetRoots) {
        std::wstring sub = modPath + L"\\" + r;
        if (HashFileStat(h, sub) && recursiveAssets) {
            HashDirRecursiveStats(h, sub, maxDepth, dummyCount);
        }
    }
    return h.Final();
}

} // namespace

FingerprintResult ComputeEnvironmentFingerprints() {
    const std::uint64_t t0 = NowMs();
    FingerprintResult res{};

    Hasher128 dirH;
    Hasher128 shdH;

    const std::uint32_t kFingerprintVersion = 2;
    dirH.UpdatePod(kFingerprintVersion);
    shdH.UpdatePod(kFingerprintVersion);

    // Layer 0: Vanilla <GameDir>\Data (lowest priority)
    std::wstring vanillaData = g_gameDir + L"Data";
    ModLayerInfo vanillaLayer{};
    vanillaLayer.key       = L"vanilla";
    vanillaLayer.path      = vanillaData;
    vanillaLayer.isVanilla = true;
    const bool underUsvfs = (GetModuleHandleW(L"usvfs_x64.dll") != nullptr);
    res.underUsvfs = underUsvfs;
    {
        Hasher128 vh;
        vh.UpdatePod(kFingerprintVersion);
        vh.UpdateWStr(ToLowerNormalizePath(vanillaData.c_str()));
        if (!underUsvfs) {
            for (const wchar_t* r : kAssetRoots) {
                HashFileStat(vh, vanillaData + L"\\" + r);
            }
        }
        vanillaLayer.layerFp = vh.Final();
    }
    res.layers.push_back(vanillaLayer);

    Mo2IniInfo mo2{};
    if (DetectMo2Instance(mo2)) {
        res.detectedMo2Root      = mo2.rootDir;
        res.detectedModsDir      = mo2.modsDir;
        res.detectedOverwriteDir = mo2.overwriteDir;
        res.detectedProfilesDir  = mo2.profilesDir;
        res.detectedProfile      = mo2.selectedProfile;

        if (!mo2.selectedProfile.empty()) {
            std::wstring modlistPath = mo2.profilesDir + L"\\" + mo2.selectedProfile + L"\\modlist.txt";
            std::vector<std::uint8_t> modlistBytes;
            if (ReadWholeFileBytes(modlistPath, modlistBytes)) {
                res.mo2ModlistLoaded = true;
                std::string text(reinterpret_cast<const char*>(modlistBytes.data()), modlistBytes.size());
                if (text.size() >= 3 &&
                    static_cast<unsigned char>(text[0]) == 0xEF &&
                    static_cast<unsigned char>(text[1]) == 0xBB &&
                    static_cast<unsigned char>(text[2]) == 0xBF) {
                    text.erase(0, 3);
                }

                // MO2 convention: lower line number = bottom of UI = HIGHER overwrite priority.
                // Reversing gives LOWEST priority -> HIGHEST priority.
                std::vector<std::wstring> enabledTopDown;
                std::istringstream iss(text);
                std::string line;
                while (std::getline(iss, line)) {
                    if (!line.empty() && line.back() == '\r') line.pop_back();
                    if (line.size() < 2 || line[0] != '+') continue;
                    std::wstring modName = Utf8ToWide(line.substr(1));
                    if (!modName.empty()) {
                        enabledTopDown.push_back(std::move(modName));
                    }
                }

                std::reverse(enabledTopDown.begin(), enabledTopDown.end());
                res.layers.reserve(enabledTopDown.size() + 2);
                std::vector<std::size_t> deepLayerIndices;

                for (const auto& modName : enabledTopDown) {
                    std::wstring modPath = mo2.modsDir + L"\\" + modName;
                    DWORD attr = GetFileAttributesW(modPath.c_str());
                    if (attr == INVALID_FILE_ATTRIBUTES || !(attr & FILE_ATTRIBUTE_DIRECTORY)) {
                        continue;
                    }

                    ModLayerInfo layer{};
                    layer.key     = L"mod:" + modName;
                    layer.path    = modPath;
                    if (g_cfg.deepModScan || ShouldAutoDeepScanMod(modName)) {
                        deepLayerIndices.push_back(res.layers.size());
                    } else {
                        layer.layerFp = ComputeSingleModLayerFp(modPath, false, 6);
                    }
                    res.layers.push_back(std::move(layer));
                    ++res.enabledModsChecked;

                    // Decoupled ShaderCache fingerprint: ONLY hash mods that contain a Shaders\ folder!
                    std::wstring modShaders = modPath + L"\\Shaders";
                    DWORD shAttr = GetFileAttributesW(modShaders.c_str());
                    if (shAttr != INVALID_FILE_ATTRIBUTES && (shAttr & FILE_ATTRIBUTE_DIRECTORY)) {
                        shdH.UpdateWStr(modName);
                        HashDirRecursiveStats(shdH, modShaders, 6, res.shaderFilesHashed);
                    }
                    // Also track Community Shaders user settings so toggling CS features invalidates stale shader cache
                    HashFileStat(shdH, modPath + L"\\SKSE\\Plugins\\CommunityShaders\\SettingsUser.json");
                }

                if (deepLayerIndices.size() == 1) {
                    const std::size_t li = deepLayerIndices[0];
                    res.layers[li].layerFp = ComputeSingleModLayerFp(res.layers[li].path, true, 32);
                } else if (deepLayerIndices.size() > 1) {
                    std::atomic<std::size_t> next{ 0 };
                    auto worker = [&]() {
                        for (;;) {
                            const std::size_t pos = next.fetch_add(1, std::memory_order_relaxed);
                            if (pos >= deepLayerIndices.size()) break;
                            const std::size_t li = deepLayerIndices[pos];
                            res.layers[li].layerFp = ComputeSingleModLayerFp(res.layers[li].path, true, 32);
                        }
                    };
                    const unsigned int hw = std::thread::hardware_concurrency();
                    const std::size_t numThreads = std::min<std::size_t>(
                        deepLayerIndices.size(),
                        std::min(8u, std::max(2u, hw)));
                    std::vector<std::thread> threads;
                    threads.reserve(numThreads);
                    for (std::size_t t = 0; t < numThreads; ++t) {
                        threads.emplace_back(worker);
                    }
                    for (auto& th : threads) {
                        th.join();
                    }
                }
            }
        }

        // Highest priority layer: MO2 overwrite
        DWORD owAttr = GetFileAttributesW(mo2.overwriteDir.c_str());
        if (owAttr != INVALID_FILE_ATTRIBUTES && (owAttr & FILE_ATTRIBUTE_DIRECTORY)) {
            ModLayerInfo owLayer{};
            owLayer.key         = L"overwrite";
            owLayer.path        = mo2.overwriteDir;
            owLayer.isOverwrite = true;
            owLayer.layerFp     = ComputeSingleModLayerFp(mo2.overwriteDir, true, g_cfg.deepModScan ? 32 : 6);
            res.layers.push_back(std::move(owLayer));

            std::wstring owShaders = mo2.overwriteDir + L"\\Shaders";
            DWORD owShAttr = GetFileAttributesW(owShaders.c_str());
            if (owShAttr != INVALID_FILE_ATTRIBUTES && (owShAttr & FILE_ATTRIBUTE_DIRECTORY)) {
                shdH.UpdateWStr(L"overwrite");
                HashDirRecursiveStats(shdH, owShaders, 6, res.shaderFilesHashed);
            }
            HashFileStat(shdH, mo2.overwriteDir + L"\\SKSE\\Plugins\\CommunityShaders\\SettingsUser.json");
        }
    } else {
        // Non-MO2 fallback (Vortex / NMM / Wrye Bash / manual installs)
        if (!underUsvfs) {
            HashFileStat(dirH, vanillaData + L"\\vortex.deployment.json");
            HashFileStat(dirH, vanillaData + L"\\__folder_managed_by_vortex");

            PWSTR localApp = nullptr;
            if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &localApp)) && localApp) {
                const wchar_t* gameSub = IsRunningSkyrimVR() ? L"\\Skyrim VR" : L"\\Skyrim Special Edition";
                std::wstring pluginsDir = std::wstring(localApp) + gameSub;
                CoTaskMemFree(localApp);
                HashFileContent(dirH, pluginsDir + L"\\plugins.txt");
                HashFileContent(dirH, pluginsDir + L"\\loadorder.txt");
            }

            if (g_cfg.deepModScan) {
                const std::uint8_t deepTag = 1;
                dirH.UpdatePod(deepTag);
            }

            std::uint32_t dummyFiles = 0;
            for (const wchar_t* r : kAssetRoots) {
                std::wstring sub = vanillaData + L"\\" + r;
                if (_wcsicmp(r, L"interface") == 0) {
                    DWORD subAttr = GetFileAttributesW(sub.c_str());
                    if (subAttr != INVALID_FILE_ATTRIBUTES && (subAttr & FILE_ATTRIBUTE_DIRECTORY)) {
                        dirH.UpdateWStr(sub);
                        dirH.UpdatePod(subAttr);
                        HashDirRecursiveStats(dirH, sub, g_cfg.deepModScan ? 32 : 4, dummyFiles, true);
                    }
                } else if (HashFileStat(dirH, sub)) {
                    HashDirRecursiveStats(dirH, sub, g_cfg.deepModScan ? 32 : 1, dummyFiles, false);
                }
            }

            if (!g_cfg.deepModScan) {
                std::wstring oarDir = vanillaData + L"\\meshes\\actors\\character\\animations\\OpenAnimationReplacer";
                DWORD oarAttr = GetFileAttributesW(oarDir.c_str());
                if (oarAttr != INVALID_FILE_ATTRIBUTES && (oarAttr & FILE_ATTRIBUTE_DIRECTORY)) {
                    dirH.UpdateWStr(oarDir);
                    dirH.UpdatePod(oarAttr);
                    HashDirRecursiveStats(dirH, oarDir, 16, dummyFiles, false);
                }
            }
        }

        // Hash game Data\Shaders directly
        std::wstring gameShaders = g_gameDir + L"Data\\Shaders";
        DWORD attr = GetFileAttributesW(gameShaders.c_str());
        if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY)) {
            HashDirRecursiveStats(shdH, gameShaders, 6, res.shaderFilesHashed);
        }
        HashFileStat(shdH, g_gameDir + L"Data\\SKSE\\Plugins\\CommunityShaders\\SettingsUser.json");
    }

    if (underUsvfs && !res.mo2ModlistLoaded) {
        res.unsafeToCache = true;
        SFS_LOG("[Fingerprint] WARN: Running under MO2 USVFS, but modlist.txt could not be loaded; DirCache will be safely bypassed for this launch.");
    }

    // Ordered dirFingerprint captures additions, deletions, updates, AND reordering!
    for (const auto& layer : res.layers) {
        dirH.UpdateWStr(layer.key);
        dirH.UpdatePod(layer.layerFp.hi);
        dirH.UpdatePod(layer.layerFp.lo);
    }

    // Include d3dcompiler_47.dll in ShaderCache fingerprint
    wchar_t sysDir[MAX_PATH]{};
    if (GetSystemDirectoryW(sysDir, MAX_PATH) > 0) {
        HashFileStat(shdH, std::wstring(sysDir) + L"\\d3dcompiler_47.dll");
    }

    res.dirFingerprint    = dirH.Final();
    res.shaderFingerprint = shdH.Final();
    res.valid             = true;
    res.elapsedMs         = NowMs() - t0;
    return res;
}

} // namespace sfs
