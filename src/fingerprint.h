#pragma once

#include "hash128.h"
#include <cstdint>
#include <string>
#include <vector>

namespace sfs {

struct ModLayerInfo {
    std::wstring key;         // Unique logical key (e.g. "vanilla", "mod:<name>", "overwrite")
    std::wstring path;        // Real filesystem root path (no trailing \)
    Hash128      layerFp{};   // Per-mod fast fingerprint
    bool         isVanilla{ false };
    bool         isOverwrite{ false };
};

struct FingerprintResult {
    bool                      valid{ false };
    Hash128                   dirFingerprint{};    // Ordered hash of all enabled layers' (key, layerFp)
    Hash128                   shaderFingerprint{}; // Hash of ONLY Shaders\ folders + d3dcompiler_47.dll
    std::wstring              detectedMo2Root;
    std::wstring              detectedModsDir;
    std::wstring              detectedOverwriteDir;
    std::wstring              detectedProfilesDir;
    std::wstring              detectedProfile;
    std::vector<ModLayerInfo> layers;              // Lowest priority -> highest priority (Vanilla -> Mods -> Overwrite)
    std::uint32_t             enabledModsChecked{ 0 };
    std::uint32_t             shaderFilesHashed{ 0 };
    std::uint64_t             elapsedMs{ 0 };
    bool                      underUsvfs{ false };
    bool                      mo2ModlistLoaded{ false };
    bool                      unsafeToCache{ false };
};

// Computes per-layer fingerprints and decoupled shader fingerprint directly on NVMe.
FingerprintResult ComputeEnvironmentFingerprints();

} // namespace sfs
