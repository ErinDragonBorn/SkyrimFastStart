#pragma once

#include "dir_table.h"
#include "fingerprint.h"

#include <cstdint>
#include <memory>

namespace sfs {

struct IncrementalBuildStats {
    bool          succeeded{ false };
    std::uint32_t totalLayers{ 0 };
    std::uint32_t cardsReused{ 0 };
    std::uint32_t cardsRebuilt{ 0 };
    std::uint32_t mergedDirs{ 0 };
    std::uint32_t mergedEntries{ 0 };
    std::uint64_t scanLoadMs{ 0 };
    std::uint64_t mergeMs{ 0 };
};

// Deletes all *.card files in <CacheDir>\ModCards\ and returns the count removed.
std::uint32_t ClearModCardsCache();

// Loads unchanged per-MOD cards from <CacheDir>\ModCards\, rescans ONLY changed/new mod folders
// directly on NVMe in parallel, writes updated cards atomically, and merges all enabled layers
// in exact MO2 priority order (lowest -> highest) into an immutable DirTable.
bool BuildMergedDirTableIncremental(
    const FingerprintResult&         fp,
    bool                             forceRebuild,
    std::shared_ptr<const DirTable>& outTable,
    IncrementalBuildStats&           outStats);

// Zero-setup first-launch bootstrap for MO2 users without an existing ModCards\vanilla.card:
// Scans/caches all non-vanilla layers directly on NVMe in parallel, subtracts them from the
// USVFS-recorded full Data table, and saves the remainder as ModCards\vanilla.card so Launch #2
// enters full v2.x per-MOD incremental mode automatically.
bool BootstrapVanillaCardFromRecordedTable(
    const FingerprintResult& fp,
    const DirTable&          recordedTable);

// Fast multi-threaded active scan of <dataDir>\<kAssetRoots> for non-MO2 installs
// (Vortex / NMM / Wrye Bash / manual), enabling immediate REPLAY MODE on launch #1
// and after mod changes without waiting for Skyrim to walk Data\ single-threaded.
bool BuildDirectDataDirTable(
    const std::wstring&              dataDir,
    std::shared_ptr<const DirTable>& outTable,
    std::uint64_t&                   outScanMs);

} // namespace sfs
