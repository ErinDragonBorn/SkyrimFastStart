#pragma once

#include "hash128.h"
#include <cstdint>

namespace sfs {

struct ShaderCacheStats {
    std::uint64_t hits{ 0 };
    std::uint64_t misses{ 0 };
    std::uint64_t savedBytes{ 0 };
    std::uint64_t compileMissMs{ 0 };
    std::uint64_t cacheHitMs{ 0 };
};

// Installs disk-backed DXBC cache hooks on d3dcompiler_47.dll (D3DCompile & D3DCompileFromFile).
// Safe to call at kMessage_PostLoad (after CommunityShaders.dll has loaded d3dcompiler_47.dll).
bool InitShaderCache(const Hash128& shaderTreeFingerprint, bool forceRebuild);

ShaderCacheStats GetShaderCacheStats();
void LogShaderCacheSummary();

} // namespace sfs
