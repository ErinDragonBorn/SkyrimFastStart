#include "common.h"
#include "dir_cache.h"
#include "fingerprint.h"
#include "shader_cache.h"

#include <MinHook.h>
#include <atomic>
#include <cstdint>

namespace {

// Minimal SKSE64 interface definitions (SE 1.5.97 + AE 1.6.x+)
struct PluginInfo {
    enum { kInfoVersion = 1 };
    std::uint32_t infoVersion;
    const char*   name;
    std::uint32_t version;
};

// Exact 848-byte SKSEPluginVersionData layout required by SKSE64 AE (1.6.x+)
struct SKSEPluginVersionData {
    enum {
        kVersionIndependent_Signatures     = 1 << 1,
        kVersionIndependentEx_NoStructUse  = 1 << 0
    };

    std::uint32_t dataVersion;            // 0x000
    std::uint32_t pluginVersion;          // 0x004
    char          name[256];              // 0x008
    char          author[256];            // 0x108
    char          supportEmail[252];      // 0x208
    std::uint32_t versionIndependenceEx;  // 0x304
    std::uint32_t versionIndependence;    // 0x308
    std::uint32_t compatibleVersions[16]; // 0x30C
    std::uint32_t seVersionRequired;      // 0x34C
};
static_assert(sizeof(SKSEPluginVersionData) == 848, "SKSEPluginVersionData must be 848 bytes");

using PluginHandle = std::uint32_t;

struct SKSEInterface {
    std::uint32_t skseVersion;
    std::uint32_t runtimeVersion;
    std::uint32_t editorVersion;
    std::uint32_t isEditor;
    void*         (*QueryInterface)(std::uint32_t id);
    PluginHandle  (*GetPluginHandle)(void);
    std::uint32_t (*GetReleaseIndex)(void);
};

struct SKSEMessagingInterface {
    struct Message {
        const char*   sender;
        std::uint32_t type;
        std::uint32_t dataLen;
        void*         data;
    };
    using EventCallback = void (*)(Message* msg);

    enum {
        kMessage_PostLoad     = 0,
        kMessage_PostPostLoad = 1,
        kMessage_PreLoadGame  = 2,
        kMessage_PostLoadGame = 3,
        kMessage_SaveGame     = 4,
        kMessage_DeleteGame   = 5,
        kMessage_InputLoaded  = 6,
        kMessage_NewGame      = 7,
        kMessage_DataLoaded   = 8
    };

    std::uint32_t interfaceVersion;
    bool (*RegisterListener)(PluginHandle listener, const char* sender, EventCallback handler);
    bool (*Dispatch)(PluginHandle sender, std::uint32_t messageType, void* data, std::uint32_t dataLen, const char* receiver);
    void* (*GetEventDispatcher)(std::uint32_t dispatcherId);
};

constexpr std::uint32_t kInterface_Messaging = 5;
constexpr std::uint32_t kPluginVersion       = 0x01000700u; // v1.0.7

HMODULE                g_hModule{ nullptr };
std::atomic<bool>      g_preloaded{ false };
std::atomic<bool>      g_mhInitialized{ false };
sfs::FingerprintResult g_fp{};
bool                   g_forceRebuildEffective{ false };

bool EnsureMinHookInit() {
    bool expected = false;
    if (g_mhInitialized.compare_exchange_strong(expected, true)) {
        MH_STATUS st = MH_Initialize();
        if (st != MH_OK && st != MH_ERROR_ALREADY_INITIALIZED) {
            SFS_LOG("[Core] ERROR: MH_Initialize failed (%d).", static_cast<int>(st));
            g_mhInitialized.store(false);
            return false;
        }
    }
    return true;
}

void DoPreloadInit(const char* caller) {
    bool expected = false;
    if (!g_preloaded.compare_exchange_strong(expected, true)) {
        return;
    }

    sfs::InitPaths(g_hModule);

    g_forceRebuildEffective = sfs::g_cfg.forceRebuild;

    SFS_LOG("============================================================");
    SFS_LOG("SkyrimFastStart v1.0.7 initializing via %s", caller);
    SFS_LOG("GameDir  : %s", sfs::WideToUtf8(sfs::g_gameDir).c_str());
    SFS_LOG("CacheDir : %s", sfs::WideToUtf8(sfs::g_cacheDir).c_str());
    SFS_LOG("IniPath  : %s", sfs::WideToUtf8(sfs::g_iniPath).c_str());
    {
        std::wstring cacheLower = sfs::ToLowerNormalizePath(sfs::g_cacheDir.c_str());
        if (!cacheLower.empty() && cacheLower.back() != L'\\') cacheLower.push_back(L'\\');
        if (!sfs::g_dataDirLower.empty() &&
            cacheLower.size() >= sfs::g_dataDirLower.size() &&
            cacheLower.compare(0, sfs::g_dataDirLower.size(), sfs::g_dataDirLower) == 0) {
            SFS_LOG("[Core] WARN: CacheDir is inside GameDir\\Data\\ — this can cause repeated cache rebuilds! Please move CacheDir outside Data\\.");
        }
    }
    SFS_LOG("Options  : DirCache=%d, ShaderCache=%d, DeepModScan=%d, DeepScanMods=%zu, ForceRebuild=%d",
            sfs::g_cfg.enableDirCache ? 1 : 0,
            sfs::g_cfg.enableShaderCache ? 1 : 0,
            sfs::g_cfg.deepModScan ? 1 : 0,
            sfs::g_cfg.deepScanMods.size(),
            g_forceRebuildEffective ? 1 : 0);

    if (!EnsureMinHookInit()) return;

    g_fp = sfs::ComputeEnvironmentFingerprints();
    SFS_LOG("[Fingerprint] Computed in %llu ms | MO2Root=%s | Profile=%s | Mods=%u | Layers=%zu | ModlistLoaded=%d | UnsafeToCache=%d | ShaderFiles=%u",
            static_cast<unsigned long long>(g_fp.elapsedMs),
            g_fp.detectedMo2Root.empty() ? "<none>" : sfs::WideToUtf8(g_fp.detectedMo2Root).c_str(),
            g_fp.detectedProfile.empty() ? "<none>" : sfs::WideToUtf8(g_fp.detectedProfile).c_str(),
            static_cast<unsigned>(g_fp.enabledModsChecked),
            g_fp.layers.size(),
            g_fp.mo2ModlistLoaded ? 1 : 0,
            g_fp.unsafeToCache ? 1 : 0,
            static_cast<unsigned>(g_fp.shaderFilesHashed));
    if (!g_fp.detectedMo2Root.empty()) {
        SFS_LOG("[Fingerprint] ModsDir=%s | OverwriteDir=%s | ProfilesDir=%s",
                sfs::WideToUtf8(g_fp.detectedModsDir).c_str(),
                sfs::WideToUtf8(g_fp.detectedOverwriteDir).c_str(),
                sfs::WideToUtf8(g_fp.detectedProfilesDir).c_str());
    }
    SFS_LOG("[Fingerprint] DirFP=%s | ShaderFP=%s",
            g_fp.dirFingerprint.ToHex().c_str(),
            g_fp.shaderFingerprint.ToHex().c_str());

    if (sfs::g_cfg.enableDirCache) {
        sfs::IncrementalBuildStats buildStats{};
        sfs::InitDirCacheV2(g_fp, g_forceRebuildEffective, &buildStats);
        if (buildStats.succeeded) {
            SFS_LOG("[ModCache] Summary: cardsReused=%u, cardsRebuilt=%u, scanLoad=%llu ms, merge=%llu ms",
                    static_cast<unsigned>(buildStats.cardsReused),
                    static_cast<unsigned>(buildStats.cardsRebuilt),
                    static_cast<unsigned long long>(buildStats.scanLoadMs),
                    static_cast<unsigned long long>(buildStats.mergeMs));
        }
    }
}

void OnSKSEMessage(SKSEMessagingInterface::Message* msg) {
    if (!msg) return;

    if (msg->type == SKSEMessagingInterface::kMessage_PostLoad) {
        SFS_LOG("[SKSE] kMessage_PostLoad received.");
        if (sfs::g_cfg.enableShaderCache) {
            sfs::InitShaderCache(g_fp.shaderFingerprint, g_forceRebuildEffective);
        }
    } else if (msg->type == SKSEMessagingInterface::kMessage_InputLoaded) {
        SFS_LOG("[SKSE] kMessage_InputLoaded received.");
        if (sfs::g_cfg.enableShaderCache) {
            sfs::LogShaderCacheSummary();
        }
    } else if (msg->type == SKSEMessagingInterface::kMessage_DataLoaded) {
        SFS_LOG("[SKSE] kMessage_DataLoaded received.");
        if (sfs::g_cfg.enableDirCache) {
            sfs::FlushDirCacheToDisk(&g_fp);
            if (sfs::g_cfg.disableDirCacheAtDataLoaded) {
                sfs::DeactivateDirCache();
            }
        }
        if (sfs::g_cfg.enableShaderCache) {
            sfs::LogShaderCacheSummary();
        }
        if (g_forceRebuildEffective) {
            sfs::ResetForceRebuildInIni();
            g_forceRebuildEffective = false;
        }
    }
}

} // namespace

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ul_reason_for_call, LPVOID /*lpReserved*/) {
    if (ul_reason_for_call == DLL_PROCESS_ATTACH) {
        g_hModule = hModule;
        DisableThreadLibraryCalls(hModule);
    }
    return TRUE;
}

// Called by SKSE64 Plugin Preloader (d3dx9_42.dll) BEFORE Skyrim initializes Data\ loose files!
extern "C" __declspec(dllexport) void Initialize() {
    DoPreloadInit("Preloader::Initialize");
}

// AE 1.6.x+ universal version descriptor (no Address Library or struct layout dependency)
extern "C" __declspec(dllexport) const SKSEPluginVersionData SKSEPlugin_Version = {
    1,
    kPluginVersion,
    "SkyrimFastStart",
    "SkyrimFastStart",
    "",
    SKSEPluginVersionData::kVersionIndependentEx_NoStructUse,
    SKSEPluginVersionData::kVersionIndependent_Signatures,
    { 0 },
    0
};

// SE 1.5.97 query export
extern "C" __declspec(dllexport) bool SKSEPlugin_Query(const SKSEInterface* skse, PluginInfo* info) {
    if (!info) return false;
    info->infoVersion = PluginInfo::kInfoVersion;
    info->name        = "SkyrimFastStart";
    info->version     = kPluginVersion;
    if (skse && skse->isEditor) return false;
    return true;
}

// Common SE + AE load entry point
extern "C" __declspec(dllexport) bool SKSEPlugin_Load(const SKSEInterface* skse) {
    DoPreloadInit("SKSEPlugin_Load");

    if (skse && skse->QueryInterface && skse->GetPluginHandle) {
        auto* messaging = static_cast<SKSEMessagingInterface*>(skse->QueryInterface(kInterface_Messaging));
        if (messaging && messaging->RegisterListener) {
            messaging->RegisterListener(skse->GetPluginHandle(), "SKSE", OnSKSEMessage);
            SFS_LOG("[SKSE] Registered SKSE message listener.");
        }
    }
    return true;
}
