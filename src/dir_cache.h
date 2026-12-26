#pragma once

#include "fingerprint.h"
#include "hash128.h"
#include "mod_cache.h"
#include <cstdint>
#include <string>

namespace sfs {

struct DirCacheStats {
    bool          loadedFromDisk{ false };
    bool          savedToDisk{ false };
    std::uint32_t cachedDirCount{ 0 };
    std::uint32_t cachedEntryCount{ 0 };
    std::uint64_t findHits{ 0 };
    std::uint64_t findMisses{ 0 };
    std::uint64_t attrHits{ 0 };
    std::uint64_t attrMisses{ 0 };
    std::uint64_t loadMs{ 0 };
    std::uint64_t saveMs{ 0 };
};

// v1.0 directory cache initialization (fast-path snapshot or passive record fallback).
bool InitDirCache(const Hash128& envFingerprint, bool forceRebuild);

// v2.0 incremental per-MOD directory cache initialization:
// 1. Fast path: load merged snapshot if fp.dirFingerprint matches (~140 ms).
// 2. Incremental path: reuse unchanged mod cards, rescan ONLY changed/new mod folders on NVMe,
//    merge in exact MO2 priority order, save new merged snapshot, and enter REPLAY MODE immediately.
// 3. Fallback: v1.0 passive record mode if non-MO2 or vanilla.card missing under USVFS.
bool InitDirCacheV2(const FingerprintResult& fp, bool forceRebuild, IncrementalBuildStats* outStats = nullptr);

// Flushes recorded directory snapshot to disk (if new directories were recorded during startup).
// When fp is provided for an MO2 install lacking ModCards\vanilla.card, automatically bootstraps
// vanilla.card + per-mod cards so Launch #2 enters full v2.x incremental mode.
bool FlushDirCacheToDisk(const FingerprintResult* fp = nullptr);

// Deactivates directory cache interception for new queries (safe to call at kMessage_DataLoaded).
void DeactivateDirCache();

// Returns live statistics.
DirCacheStats GetDirCacheStats();

// Exposes wildcard matcher for unit testing.
bool WinWildcardMatch(const wchar_t* pattern, const wchar_t* text) noexcept;

} // namespace sfs
