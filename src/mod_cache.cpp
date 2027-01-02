#include "mod_cache.h"
#include "common.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace sfs {

namespace {

constexpr std::uint32_t kModCardMagic   = 0x434D4653u; // 'SFMC'
constexpr std::uint32_t kModCardVersion = 3u;

#pragma pack(push, 1)
struct ModCardHeader {
    std::uint32_t magic;
    std::uint32_t version;
    std::uint64_t layerFpHi;
    std::uint64_t layerFpLo;
    std::uint32_t dirCount;
    std::uint32_t totalEntries;
};
#pragma pack(pop)

struct CardDir {
    std::wstring             relDir; // lowercase normalized, e.g. "meshes\\actors\\character"
    FILETIME                 dirMtime{};
    std::vector<CachedEntry> entries;
};

struct ModCardData {
    std::vector<CardDir> dirs;
    std::uint32_t        totalEntries{ 0 };
};

bool EndsWithMohidden(const wchar_t* name, std::size_t len) noexcept {
    constexpr const wchar_t kSuffix[] = L".mohidden";
    constexpr std::size_t kSuffixLen = 9;
    if (len < kSuffixLen) return false;
    return _wcsnicmp(name + (len - kSuffixLen), kSuffix, kSuffixLen) == 0;
}

std::wstring BuildCardFilePath(const std::wstring& cardsRoot, const ModLayerInfo& layer) {
    if (layer.isVanilla) {
        return cardsRoot + L"\\vanilla.card";
    }
    Hasher128 h;
    h.UpdateWStr(layer.key);
    return cardsRoot + L"\\" + h.Final().ToWHex() + L".card";
}

bool LoadModCard(
    const std::wstring& path,
    const Hash128&      expectedFp,
    bool                acceptAnyFp,
    const std::wstring& layerRootPath,
    ModCardData&        outCard)
{
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;

    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart < static_cast<LONGLONG>(sizeof(ModCardHeader)) || sz.QuadPart > 256LL * 1024 * 1024) {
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

    ModCardHeader hdr{};
    std::memcpy(&hdr, ptr, sizeof(hdr));
    ptr += sizeof(hdr);

    if (hdr.magic != kModCardMagic || hdr.version != kModCardVersion) {
        return false;
    }
    if (!acceptAnyFp && (hdr.layerFpHi != expectedFp.hi || hdr.layerFpLo != expectedFp.lo)) {
        return false;
    }

    outCard.dirs.clear();
    outCard.dirs.resize(hdr.dirCount);
    outCard.totalEntries = hdr.totalEntries;

    for (std::uint32_t d = 0; d < hdr.dirCount; ++d) {
        if (ptr + 14 > end) return false;
        std::uint16_t dirLen = 0;
        std::uint32_t entCount = 0;
        FILETIME dirMtime{};
        std::memcpy(&dirLen, ptr, 2); ptr += 2;
        std::memcpy(&entCount, ptr, 4); ptr += 4;
        std::memcpy(&dirMtime, ptr, 8); ptr += 8;
        const std::size_t dirBytes = static_cast<std::size_t>(dirLen) * sizeof(wchar_t);
        if (ptr + dirBytes > end) return false;

        CardDir& cd = outCard.dirs[d];
        cd.dirMtime = dirMtime;
        cd.relDir.assign(reinterpret_cast<const wchar_t*>(ptr), dirLen);
        ptr += dirBytes;
        cd.entries.resize(entCount);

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
        }
    }

    if (!acceptAnyFp && !layerRootPath.empty()) {
        for (const auto& cd : outCard.dirs) {
            std::wstring fullDir = layerRootPath + L"\\" + cd.relDir;
            WIN32_FILE_ATTRIBUTE_DATA fad{};
            if (!GetFileAttributesExW(fullDir.c_str(), GetFileExInfoStandard, &fad) ||
                !(fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
                fad.ftLastWriteTime.dwLowDateTime != cd.dirMtime.dwLowDateTime ||
                fad.ftLastWriteTime.dwHighDateTime != cd.dirMtime.dwHighDateTime) {
                outCard.dirs.clear();
                outCard.totalEntries = 0;
                return false;
            }
        }
    }

    return true;
}

bool SaveModCardAtomic(const std::wstring& path, const Hash128& layerFp, const ModCardData& card) {
    std::vector<std::uint8_t> buf;
    buf.reserve(static_cast<std::size_t>(card.totalEntries) * 80 + 256);

    auto appendBytes = [&](const void* src, std::size_t n) {
        const auto* p = static_cast<const std::uint8_t*>(src);
        buf.insert(buf.end(), p, p + n);
    };

    ModCardHeader hdr{};
    hdr.magic        = kModCardMagic;
    hdr.version      = kModCardVersion;
    hdr.layerFpHi    = layerFp.hi;
    hdr.layerFpLo    = layerFp.lo;
    hdr.dirCount     = static_cast<std::uint32_t>(card.dirs.size());
    hdr.totalEntries = card.totalEntries;
    appendBytes(&hdr, sizeof(hdr));

    for (const auto& cd : card.dirs) {
        const std::uint16_t dirLen   = static_cast<std::uint16_t>(std::min<std::size_t>(cd.relDir.size(), 65535));
        const std::uint32_t entCount = static_cast<std::uint32_t>(cd.entries.size());
        appendBytes(&dirLen, 2);
        appendBytes(&entCount, 4);
        appendBytes(&cd.dirMtime, 8);
        appendBytes(cd.relDir.data(), static_cast<std::size_t>(dirLen) * sizeof(wchar_t));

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

    wchar_t suffix[32]{};
    std::swprintf(suffix, 32, L".%lu.tmp", static_cast<unsigned long>(GetCurrentThreadId()));
    std::wstring tmpPath = path + suffix;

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
    return true;
}

void ScanLayerDirRecursive(
    const std::wstring& realDir,
    const std::wstring& relDir,
    ModCardData&        card,
    int                 depth)
{
    if (depth > 32) return;
    std::wstring pat = realDir + L"\\*";
    WIN32_FIND_DATAW fd{};
    HANDLE fh = FindFirstFileExW(pat.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (fh == INVALID_HANDLE_VALUE) return;

    CardDir cd;
    cd.relDir = relDir;
    WIN32_FILE_ATTRIBUTE_DATA dirFad{};
    if (GetFileAttributesExW(realDir.c_str(), GetFileExInfoStandard, &dirFad)) {
        cd.dirMtime = dirFad.ftLastWriteTime;
    }
    cd.entries.reserve(16);

    std::vector<std::pair<std::wstring, std::wstring>> subDirs;
    do {
        const wchar_t* nm = fd.cFileName;
        if (nm[0] == L'.' && (nm[1] == L'\0' || (nm[1] == L'.' && nm[2] == L'\0'))) {
            continue;
        }
        const std::size_t nlen = std::wcslen(nm);
        if (EndsWithMohidden(nm, nlen)) {
            continue;
        }

        CachedEntry e{};
        e.dwFileAttributes = fd.dwFileAttributes;
        e.ftCreationTime   = fd.ftCreationTime;
        e.ftLastAccessTime = fd.ftLastAccessTime;
        e.ftLastWriteTime  = fd.ftLastWriteTime;
        e.nFileSizeHigh    = fd.nFileSizeHigh;
        e.nFileSizeLow     = fd.nFileSizeLow;
        e.dwReserved0      = fd.dwReserved0;
        e.name.assign(nm, nlen);
        e.altName = fd.cAlternateFileName;
        e.nameLower.reserve(nlen);
        for (wchar_t c : e.name) e.nameLower.push_back(FastLowerW(c));

        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            subDirs.emplace_back(realDir + L"\\" + e.name, relDir + L"\\" + e.nameLower);
        }
        cd.entries.push_back(std::move(e));
    } while (FindNextFileW(fh, &fd));
    FindClose(fh);

    card.totalEntries += static_cast<std::uint32_t>(cd.entries.size());
    card.dirs.push_back(std::move(cd));

    for (const auto& sd : subDirs) {
        ScanLayerDirRecursive(sd.first, sd.second, card, depth + 1);
    }
}

void ScanLayerFromNvme(const ModLayerInfo& layer, ModCardData& outCard) {
    outCard.dirs.clear();
    outCard.totalEntries = 0;

    for (const wchar_t* root : kAssetRoots) {
        std::wstring realRoot = layer.path + L"\\" + root;
        DWORD attr = GetFileAttributesW(realRoot.c_str());
        if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY)) {
            ScanLayerDirRecursive(realRoot, std::wstring(root), outCard, 0);
        }
    }
}

CachedEntry MakeDotEntry(const wchar_t* dotName) {
    CachedEntry e{};
    e.dwFileAttributes = FILE_ATTRIBUTE_DIRECTORY;
    e.name             = dotName;
    e.nameLower        = dotName;
    return e;
}

} // namespace

std::uint32_t ClearModCardsCache() {
    if (g_cacheDir.empty()) return 0;
    const std::wstring cardsRoot = g_cacheDir + L"\\ModCards";
    const std::wstring pattern   = cardsRoot + L"\\*.card";
    WIN32_FIND_DATAW fd{};
    HANDLE fh = FindFirstFileW(pattern.c_str(), &fd);
    if (fh == INVALID_HANDLE_VALUE) return 0;

    std::uint32_t removed = 0;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        std::wstring fullPath = cardsRoot + L"\\" + fd.cFileName;
        if (DeleteFileW(fullPath.c_str())) {
            ++removed;
        }
    } while (FindNextFileW(fh, &fd));
    FindClose(fh);
    return removed;
}

bool BuildMergedDirTableIncremental(
    const FingerprintResult&         fp,
    bool                             forceRebuild,
    std::shared_ptr<const DirTable>& outTable,
    IncrementalBuildStats&           outStats)
{
    outStats = IncrementalBuildStats{};
    outStats.totalLayers = static_cast<std::uint32_t>(fp.layers.size());
    if (fp.unsafeToCache) {
        SFS_LOG("[ModCache] WARN: Unsafe MO2/USVFS state; refusing incremental build.");
        return false;
    }
    if (fp.layers.empty()) return false;

    const std::wstring cardsRoot = g_cacheDir + L"\\ModCards";
    if (!EnsureDirectoryTree(cardsRoot)) {
        SFS_LOG("[ModCache] ERROR: Cannot create ModCards directory.");
        return false;
    }

    const bool underUsvfs = (GetModuleHandleW(L"usvfs_x64.dll") != nullptr);
    const std::size_t nLayers = fp.layers.size();

    std::vector<ModCardData> loadedCards(nLayers);
    std::atomic<std::size_t> nextIdx{ 0 };
    std::atomic<std::uint32_t> reused{ 0 };
    std::atomic<std::uint32_t> rebuilt{ 0 };

    const std::uint64_t tScan0 = NowMs();

    // Under MO2 USVFS, NEVER scan <GameDir>\Data directly (that would see virtual files!).
    // Validate vanilla.card upfront before spawning workers.
    if (underUsvfs) {
        for (std::size_t i = 0; i < nLayers; ++i) {
            if (!fp.layers[i].isVanilla) continue;
            const std::wstring vanillaCardPath = BuildCardFilePath(cardsRoot, fp.layers[i]);
            if (forceRebuild || !LoadModCard(vanillaCardPath, fp.layers[i].layerFp, true, L"", loadedCards[i])) {
                DeleteFileW(vanillaCardPath.c_str());
                SFS_LOG("[ModCache] vanilla.card missing or outdated under USVFS; falling back to passive record mode.");
                outStats.scanLoadMs = NowMs() - tScan0;
                return false;
            }
            reused.fetch_add(1, std::memory_order_relaxed);
            break;
        }
    }

    unsigned int hw = std::thread::hardware_concurrency();
    const unsigned int numThreads = std::min<unsigned int>(8u, std::max<unsigned int>(2u, hw == 0 ? 4u : hw));

    auto worker = [&]() {
        for (;;) {
            const std::size_t i = nextIdx.fetch_add(1, std::memory_order_relaxed);
            if (i >= nLayers) break;

            const ModLayerInfo& layer = fp.layers[i];
            if (layer.isVanilla && underUsvfs) {
                continue;
            }
            const std::wstring cardPath = BuildCardFilePath(cardsRoot, layer);

            if (!forceRebuild && LoadModCard(cardPath, layer.layerFp, false, layer.isVanilla ? L"" : layer.path, loadedCards[i])) {
                reused.fetch_add(1, std::memory_order_relaxed);
                continue;
            }

            // Rescan ONLY this single layer directly on NVMe and atomically save its card
            ScanLayerFromNvme(layer, loadedCards[i]);
            SaveModCardAtomic(cardPath, layer.layerFp, loadedCards[i]);
            rebuilt.fetch_add(1, std::memory_order_relaxed);
        }
    };

    std::vector<std::thread> threads;
    threads.reserve(numThreads);
    for (unsigned int t = 0; t < numThreads; ++t) {
        threads.emplace_back(worker);
    }
    for (auto& th : threads) {
        th.join();
    }

    outStats.scanLoadMs   = NowMs() - tScan0;
    outStats.cardsReused  = reused.load();
    outStats.cardsRebuilt = rebuilt.load();

    // Sequential priority merge (layer 0 = vanilla lowest -> mods -> overwrite highest)
    const std::uint64_t tMerge0 = NowMs();
    auto merged = std::make_shared<DirTable>();
    merged->dirs.reserve(20000);

    for (std::size_t i = 0; i < nLayers; ++i) {
        ModCardData& card = loadedCards[i];
        for (auto& cd : card.dirs) {
            auto [it, inserted] = merged->dirs.emplace(std::move(cd.relDir), CachedDir{});
            CachedDir& dst = it->second;
            if (inserted) {
                dst.entries.reserve(cd.entries.size() + 4);
                dst.indexByLower.reserve(cd.entries.size() + 6);
                dst.entries.push_back(MakeDotEntry(L"."));
                dst.indexByLower.emplace(L".", 0u);
                dst.entries.push_back(MakeDotEntry(L".."));
                dst.indexByLower.emplace(L"..", 1u);
            }

            for (auto& e : cd.entries) {
                auto eit = dst.indexByLower.find(e.nameLower);
                if (eit != dst.indexByLower.end()) {
                    dst.entries[eit->second] = std::move(e);
                } else {
                    const std::uint32_t idx = static_cast<std::uint32_t>(dst.entries.size());
                    std::wstring keyLower = e.nameLower;
                    dst.entries.push_back(std::move(e));
                    dst.indexByLower.emplace(std::move(keyLower), idx);
                }
            }
        }
        // Free per-layer memory as we go
        card.dirs.clear();
        card.dirs.shrink_to_fit();
    }

    std::uint32_t totalEnt = 0;
    for (const auto& kv : merged->dirs) {
        totalEnt += static_cast<std::uint32_t>(kv.second.entries.size());
    }
    merged->totalEntries = totalEnt;

    outStats.mergeMs       = NowMs() - tMerge0;
    outStats.mergedDirs    = static_cast<std::uint32_t>(merged->dirs.size());
    outStats.mergedEntries = totalEnt;
    outStats.succeeded     = true;
    outTable               = std::move(merged);
    return true;
}

bool BootstrapVanillaCardFromRecordedTable(
    const FingerprintResult& fp,
    const DirTable&          recordedTable)
{
    if (fp.unsafeToCache || !fp.mo2ModlistLoaded) {
        SFS_LOG("[ModCache] WARN: Refusing vanilla.card bootstrap because MO2 modlist.txt was not loaded.");
        return false;
    }
    if (fp.layers.empty()) return false;

    const std::wstring cardsRoot = g_cacheDir + L"\\ModCards";
    if (!EnsureDirectoryTree(cardsRoot)) {
        SFS_LOG("[ModCache] ERROR: Cannot create ModCards directory for bootstrap.");
        return false;
    }

    const std::uint64_t t0 = NowMs();
    const std::size_t nLayers = fp.layers.size();
    std::vector<ModCardData> loadedCards(nLayers);
    std::atomic<std::size_t> nextIdx{ 0 };
    std::atomic<std::uint32_t> cachedMods{ 0 };

    unsigned int hw = std::thread::hardware_concurrency();
    const unsigned int numThreads = std::min<unsigned int>(8u, std::max<unsigned int>(2u, hw == 0 ? 4u : hw));

    auto worker = [&]() {
        for (;;) {
            const std::size_t i = nextIdx.fetch_add(1, std::memory_order_relaxed);
            if (i >= nLayers) break;

            const ModLayerInfo& layer = fp.layers[i];
            if (layer.isVanilla) continue;

            const std::wstring cardPath = BuildCardFilePath(cardsRoot, layer);
            if (!LoadModCard(cardPath, layer.layerFp, false, layer.path, loadedCards[i])) {
                ScanLayerFromNvme(layer, loadedCards[i]);
                SaveModCardAtomic(cardPath, layer.layerFp, loadedCards[i]);
            }
            cachedMods.fetch_add(1, std::memory_order_relaxed);
        }
    };

    std::vector<std::thread> threads;
    threads.reserve(numThreads);
    for (unsigned int t = 0; t < numThreads; ++t) {
        threads.emplace_back(worker);
    }
    for (auto& th : threads) {
        th.join();
    }

    // Collect every (relDir, nameLower) provided by any enabled MO2 mod or overwrite
    std::unordered_map<std::wstring, std::unordered_set<std::wstring>> nonVanillaSet;
    nonVanillaSet.reserve(recordedTable.dirs.size() + 64);

    for (std::size_t i = 0; i < nLayers; ++i) {
        if (fp.layers[i].isVanilla) continue;
        for (const auto& cd : loadedCards[i].dirs) {
            auto& fset = nonVanillaSet[cd.relDir];
            for (const auto& e : cd.entries) {
                fset.insert(e.nameLower);
            }
        }
        loadedCards[i].dirs.clear();
        loadedCards[i].dirs.shrink_to_fit();
    }

    // Subtract non-vanilla entries from recordedTable to isolate true vanilla Data files
    ModCardData vanillaCard;
    Hash128 vanillaFp{};
    bool foundVanillaLayer = false;
    std::wstring vanillaDataPath;
    std::wstring vanillaCardPath = cardsRoot + L"\\vanilla.card";

    for (const auto& layer : fp.layers) {
        if (layer.isVanilla) {
            vanillaFp         = layer.layerFp;
            vanillaDataPath   = layer.path;
            vanillaCardPath   = BuildCardFilePath(cardsRoot, layer);
            foundVanillaLayer = true;
            break;
        }
    }
    if (!foundVanillaLayer) return false;

    for (const auto& kv : recordedTable.dirs) {
        const std::wstring& relDir = kv.first;
        const CachedDir& recDir = kv.second;
        auto nvIt = nonVanillaSet.find(relDir);

        CardDir vDir;
        vDir.relDir = relDir;

        for (const auto& e : recDir.entries) {
            if (e.nameLower == L"." || e.nameLower == L"..") continue;
            if (nvIt != nonVanillaSet.end() && nvIt->second.count(e.nameLower) > 0) {
                continue;
            }
            vDir.entries.push_back(e);
        }

        if (!vDir.entries.empty()) {
            vanillaCard.totalEntries += static_cast<std::uint32_t>(vDir.entries.size());
            vanillaCard.dirs.push_back(std::move(vDir));
        }
    }

    // Supplement any whitelisted asset roots that were NOT passively recorded on Launch #1
    // (e.g. if Skyrim skipped walking Data\scripts\* while OAR walked Data\meshes\* — prevents SkyUI error code 7)
    for (const wchar_t* root : kAssetRoots) {
        if (recordedTable.dirs.find(std::wstring_view(root)) != recordedTable.dirs.end()) {
            continue;
        }
        std::wstring realRoot = vanillaDataPath + L"\\" + root;
        DWORD attr = GetFileAttributesW(realRoot.c_str());
        if (attr == INVALID_FILE_ATTRIBUTES || !(attr & FILE_ATTRIBUTE_DIRECTORY)) {
            continue;
        }

        ModCardData missingCard;
        ScanLayerDirRecursive(realRoot, std::wstring(root), missingCard, 0);
        std::uint32_t addedDirs = 0;
        std::uint32_t addedEntries = 0;
        for (auto& cd : missingCard.dirs) {
            if (recordedTable.dirs.find(cd.relDir) != recordedTable.dirs.end()) {
                continue;
            }
            auto nvIt = nonVanillaSet.find(cd.relDir);
            CardDir vDir;
            vDir.relDir = std::move(cd.relDir);
            for (auto& e : cd.entries) {
                if (e.nameLower == L"." || e.nameLower == L"..") continue;
                if (nvIt != nonVanillaSet.end() && nvIt->second.count(e.nameLower) > 0) {
                    continue;
                }
                vDir.entries.push_back(std::move(e));
            }
            if (!vDir.entries.empty()) {
                addedEntries += static_cast<std::uint32_t>(vDir.entries.size());
                ++addedDirs;
                vanillaCard.totalEntries += static_cast<std::uint32_t>(vDir.entries.size());
                vanillaCard.dirs.push_back(std::move(vDir));
            }
        }
        SFS_LOG("[ModCache] Bootstrap supplemented missing root '%s' (%u dirs, %u vanilla entries).",
                WideToUtf8(root).c_str(),
                static_cast<unsigned>(addedDirs),
                static_cast<unsigned>(addedEntries));
    }

    if (!SaveModCardAtomic(vanillaCardPath, vanillaFp, vanillaCard)) {
        SFS_LOG("[ModCache] ERROR: Failed to save bootstrapped vanilla.card.");
        return false;
    }

    SFS_LOG("[ModCache] Bootstrapped vanilla.card (%u dirs, %u entries) + %u mod cards in %llu ms -> next launch will use full v2.x incremental mode!",
            static_cast<unsigned>(vanillaCard.dirs.size()),
            static_cast<unsigned>(vanillaCard.totalEntries),
            static_cast<unsigned>(cachedMods.load()),
            static_cast<unsigned long long>(NowMs() - t0));
    return true;
}

bool BuildDirectDataDirTable(
    const std::wstring&              dataDir,
    std::shared_ptr<const DirTable>& outTable,
    std::uint64_t&                   outScanMs)
{
    outTable.reset();
    outScanMs = 0;
    const std::uint64_t t0 = NowMs();

    struct WorkItem {
        std::wstring realDir;
        std::wstring relDir;
    };

    std::vector<CardDir>  rootDirs;
    std::vector<WorkItem> workItems;
    rootDirs.reserve(8);
    workItems.reserve(64);

    for (const wchar_t* root : kAssetRoots) {
        std::wstring realRoot = dataDir + L"\\" + root;
        DWORD attr = GetFileAttributesW(realRoot.c_str());
        if (attr == INVALID_FILE_ATTRIBUTES || !(attr & FILE_ATTRIBUTE_DIRECTORY)) {
            continue;
        }

        std::wstring pat = realRoot + L"\\*";
        WIN32_FIND_DATAW fd{};
        HANDLE fh = FindFirstFileExW(pat.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
        if (fh == INVALID_HANDLE_VALUE) {
            continue;
        }

        CardDir cd;
        cd.relDir = root;
        cd.entries.reserve(32);

        do {
            const wchar_t* nm = fd.cFileName;
            if (nm[0] == L'.' && (nm[1] == L'\0' || (nm[1] == L'.' && nm[2] == L'\0'))) {
                continue;
            }
            const std::size_t nlen = std::wcslen(nm);
            if (EndsWithMohidden(nm, nlen)) {
                continue;
            }

            CachedEntry e{};
            e.dwFileAttributes = fd.dwFileAttributes;
            e.ftCreationTime   = fd.ftCreationTime;
            e.ftLastAccessTime = fd.ftLastAccessTime;
            e.ftLastWriteTime  = fd.ftLastWriteTime;
            e.nFileSizeHigh    = fd.nFileSizeHigh;
            e.nFileSizeLow     = fd.nFileSizeLow;
            e.dwReserved0      = fd.dwReserved0;
            e.name.assign(nm, nlen);
            e.altName = fd.cAlternateFileName;
            e.nameLower.reserve(nlen);
            for (wchar_t c : e.name) e.nameLower.push_back(FastLowerW(c));

            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                workItems.push_back(WorkItem{
                    realRoot + L"\\" + e.name,
                    cd.relDir + L"\\" + e.nameLower
                });
            }
            cd.entries.push_back(std::move(e));
        } while (FindNextFileW(fh, &fd));
        FindClose(fh);

        rootDirs.push_back(std::move(cd));
    }

    if (rootDirs.empty()) {
        return false;
    }

    std::vector<ModCardData> threadCards;
    if (!workItems.empty()) {
        unsigned int hw = std::thread::hardware_concurrency();
        const std::size_t numThreads = std::min<std::size_t>(
            workItems.size(),
            std::min<std::size_t>(8u, std::max<std::size_t>(2u, hw == 0 ? 4u : hw)));
        threadCards.resize(numThreads);
        std::atomic<std::size_t> nextIdx{ 0 };

        auto worker = [&](std::size_t tid) {
            ModCardData& localCard = threadCards[tid];
            for (;;) {
                const std::size_t i = nextIdx.fetch_add(1, std::memory_order_relaxed);
                if (i >= workItems.size()) break;
                ScanLayerDirRecursive(workItems[i].realDir, workItems[i].relDir, localCard, 1);
            }
        };

        std::vector<std::thread> threads;
        threads.reserve(numThreads);
        for (std::size_t t = 0; t < numThreads; ++t) {
            threads.emplace_back(worker, t);
        }
        for (auto& th : threads) {
            th.join();
        }
    }

    auto merged = std::make_shared<DirTable>();
    std::size_t estDirs = rootDirs.size();
    for (const auto& tc : threadCards) estDirs += tc.dirs.size();
    merged->dirs.reserve(estDirs + 64);

    auto insertCardDir = [&](CardDir& cd) {
        auto [it, inserted] = merged->dirs.emplace(std::move(cd.relDir), CachedDir{});
        CachedDir& dst = it->second;
        if (inserted) {
            dst.entries.reserve(cd.entries.size() + 2);
            dst.indexByLower.reserve(cd.entries.size() + 4);
            dst.entries.push_back(MakeDotEntry(L"."));
            dst.indexByLower.emplace(L".", 0u);
            dst.entries.push_back(MakeDotEntry(L".."));
            dst.indexByLower.emplace(L"..", 1u);
        }
        for (auto& e : cd.entries) {
            auto eit = dst.indexByLower.find(e.nameLower);
            if (eit != dst.indexByLower.end()) {
                dst.entries[eit->second] = std::move(e);
            } else {
                const std::uint32_t idx = static_cast<std::uint32_t>(dst.entries.size());
                std::wstring keyLower = e.nameLower;
                dst.entries.push_back(std::move(e));
                dst.indexByLower.emplace(std::move(keyLower), idx);
            }
        }
    };

    for (auto& cd : rootDirs) {
        insertCardDir(cd);
    }
    for (auto& tc : threadCards) {
        for (auto& cd : tc.dirs) {
            insertCardDir(cd);
        }
        tc.dirs.clear();
        tc.dirs.shrink_to_fit();
    }

    std::uint32_t totalEnt = 0;
    for (const auto& kv : merged->dirs) {
        totalEnt += static_cast<std::uint32_t>(kv.second.entries.size());
    }
    merged->totalEntries = totalEnt;

    outScanMs = NowMs() - t0;
    if (merged->dirs.empty()) {
        return false;
    }
    outTable = std::move(merged);
    return true;
}

} // namespace sfs
