#include "../src/common.h"
#include "../src/dir_cache.h"
#include "../src/fingerprint.h"
#include "../src/hash128.h"
#include "../src/mod_cache.h"
#include "../src/shader_cache.h"

#include <d3dcompiler.h>
#include <MinHook.h>

#include <cassert>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

static void CreateTextFile(const std::wstring& path, const char* content) {
    std::ofstream ofs(path, std::ios::binary);
    ofs << content;
}

static std::vector<std::wstring> EnumDirA(const std::string& pattern) {
    std::vector<std::wstring> out;
    WIN32_FIND_DATAA fd{};
    HANDLE h = FindFirstFileA(pattern.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return out;
    do {
        out.push_back(sfs::Utf8ToWide(fd.cFileName));
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    return out;
}

static std::vector<std::wstring> EnumDirW(const std::wstring& pattern) {
    std::vector<std::wstring> out;
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, 0);
    if (h == INVALID_HANDLE_VALUE) return out;
    do {
        out.push_back(fd.cFileName);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return out;
}

static std::wstring GetEnvW(const wchar_t* name) {
    wchar_t buf[2048]{};
    DWORD n = GetEnvironmentVariableW(name, buf, 2048);
    if (n == 0 || n >= 2048) return {};
    return std::wstring(buf, n);
}

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::printf("=== SkyrimFastStart Unit Test ===\n");

    // 1. Test wildcard matcher
    assert(sfs::WinWildcardMatch(L"*", L"abc.hkx"));
    assert(sfs::WinWildcardMatch(L"*.*", L"noextension"));
    assert(sfs::WinWildcardMatch(L"*.hkx", L"idle.hkx"));
    assert(!sfs::WinWildcardMatch(L"*.hkx", L"idle.nif"));
    assert(sfs::WinWildcardMatch(L"test_?.json", L"test_1.json"));
    assert(!sfs::WinWildcardMatch(L"test_?.json", L"test_12.json"));
    std::printf("[PASS] Wildcard matcher\n");

    // 2. Setup temporary sandbox under %TEMP%
    wchar_t tmpBuf[MAX_PATH]{};
    DWORD tn = GetTempPathW(MAX_PATH, tmpBuf);
    assert(tn > 0 && tn < MAX_PATH);
    const std::wstring sandbox = std::wstring(tmpBuf) + L"SkyrimFastStart_Test_" + std::to_wstring(GetCurrentProcessId());
    const std::wstring gameDir = sandbox + L"\\Game\\";
    const std::wstring cacheDir = sandbox + L"\\Cache";
    std::error_code ec;
    std::filesystem::remove_all(sandbox, ec);

    sfs::EnsureDirectoryTree(gameDir + L"Data\\meshes\\actors\\character\\animations");
    sfs::EnsureDirectoryTree(gameDir + L"Data\\textures\\test");
    sfs::EnsureDirectoryTree(cacheDir);

    CreateTextFile(gameDir + L"Data\\meshes\\actors\\character\\animations\\idle.hkx", "hkx1");
    CreateTextFile(gameDir + L"Data\\meshes\\actors\\character\\animations\\walk.hkx", "hkx2");
    CreateTextFile(gameDir + L"Data\\meshes\\actors\\character\\animations\\config.json", "{}");
    CreateTextFile(gameDir + L"Data\\textures\\test\\diffuse.dds", "dds");

    sfs::g_gameDir      = gameDir;
    sfs::g_gameDirLower = sfs::ToLowerNormalizePath(gameDir.c_str());
    sfs::g_dataDirLower = sfs::ToLowerNormalizePath((gameDir + L"Data\\").c_str());
    sfs::g_cacheDir     = cacheDir;
    sfs::g_cfg.logLevel = 1;
    sfs::g_logPath      = sandbox + L"\\test.log";

    assert(MH_Initialize() == MH_OK);

    const sfs::Hash128 fp{ 0x1122334455667788ULL, 0x99AABBCCDDEEFF00ULL };

    // Phase 1: Record Mode via ANSI FindFirstFileA
    assert(sfs::InitDirCache(fp, false));
    auto st0 = sfs::GetDirCacheStats();
    assert(!st0.loadedFromDisk);

    std::string meshesRootA = sfs::WideToUtf8(gameDir + L"Data\\meshes\\*");
    std::string animDirA    = sfs::WideToUtf8(gameDir + L"Data\\meshes\\actors\\character\\animations\\*");
    auto r1 = EnumDirA(meshesRootA);
    auto r2 = EnumDirA(animDirA);
    assert(r1.size() >= 3);
    assert(r2.size() >= 5);

    auto stAfterRec = sfs::GetDirCacheStats();
    assert(stAfterRec.cachedDirCount >= 2);
    std::printf("[PASS] Passive record via FindFirstFileA (dirs=%u, entries=%u)\n",
                stAfterRec.cachedDirCount, stAfterRec.cachedEntryCount);

    // Same-session OAR-style FindFirstFileExW query hits RAM cache
    auto r3 = EnumDirW(gameDir + L"Data\\meshes\\actors\\character\\animations\\*.hkx");
    assert(r3.size() == 2);
    assert(sfs::GetDirCacheStats().findHits >= 1);
    std::printf("[PASS] Same-session FindFirstFileExW hit\n");

    // GetFileAttributesW/A positive & negative hits
    DWORD a1 = GetFileAttributesW((gameDir + L"Data\\meshes\\actors\\character\\animations\\idle.hkx").c_str());
    assert(a1 != INVALID_FILE_ATTRIBUTES && !(a1 & FILE_ATTRIBUTE_DIRECTORY));
    DWORD a2 = GetFileAttributesW((gameDir + L"Data\\meshes\\actors\\character\\animations\\does_not_exist.hkx").c_str());
    assert(a2 == INVALID_FILE_ATTRIBUTES && GetLastError() == ERROR_FILE_NOT_FOUND);
    DWORD a3 = GetFileAttributesA(sfs::WideToUtf8(gameDir + L"Data\\meshes\\actors\\character\\animations\\walk.hkx").c_str());
    assert(a3 != INVALID_FILE_ATTRIBUTES);
    assert(sfs::GetDirCacheStats().attrHits >= 3);
    std::printf("[PASS] GetFileAttributes W/A hits & negative hits\n");

    assert(sfs::FlushDirCacheToDisk());
    sfs::DeactivateDirCache();

    // Phase 2: Replay Mode from disk snapshot
    assert(sfs::InitDirCache(fp, false));
    auto stReplay0 = sfs::GetDirCacheStats();
    assert(stReplay0.loadedFromDisk && stReplay0.cachedDirCount >= 2);

    const auto hitsBeforeA = sfs::GetDirCacheStats().findHits;
    auto rReplayA = EnumDirA(animDirA);
    assert(rReplayA.size() == r2.size());
    assert(sfs::GetDirCacheStats().findHits == hitsBeforeA + 1);
    std::printf("[PASS] Snapshot replay via FindFirstFileA\n");

    wchar_t oldCwd[MAX_PATH]{};
    GetCurrentDirectoryW(MAX_PATH, oldCwd);
    SetCurrentDirectoryW(gameDir.c_str());
    const auto hitsBeforeRel = sfs::GetDirCacheStats().findHits;
    auto rRel = EnumDirW(L"data\\meshes\\actors\\character\\animations\\*.json");
    SetCurrentDirectoryW(oldCwd);
    assert(rRel.size() == 1);
    assert(sfs::GetDirCacheStats().findHits == hitsBeforeRel + 1);
    std::printf("[PASS] Relative path replay\n");

    const auto hitsBeforeNeg = sfs::GetDirCacheStats().findHits;
    auto rNeg = EnumDirW(gameDir + L"Data\\meshes\\nonexistent_sub\\*");
    assert(rNeg.empty());
    assert(sfs::GetDirCacheStats().findHits == hitsBeforeNeg + 1);
    std::printf("[PASS] Negative directory lookup hit\n");

    sfs::DeactivateDirCache();

    // Phase 3: Shader Compiler Disk Cache (D3DCompileFromFile)
    const sfs::Hash128 shdFp{ 0xAA55AA55AA55AA55ULL, 0x123456789ABCDEF0ULL };
    assert(sfs::InitShaderCache(shdFp, true));

    const char* hlsl =
        "RWTexture2D<float4> OutTex : register(u0);\n"
        "[numthreads(8,8,1)]\n"
        "void main(uint3 id : SV_DispatchThreadID) {\n"
        "    OutTex[id.xy] = float4(1.0, 0.5, 0.25, 1.0);\n"
        "}\n";

    std::wstring hlslPath = sandbox + L"\\test_cs.hlsl";
    CreateTextFile(hlslPath, hlsl);

    ID3DBlob* b1 = nullptr;
    ID3DBlob* b2 = nullptr;
    ID3DBlob* err = nullptr;
    assert(SUCCEEDED(D3DCompileFromFile(hlslPath.c_str(), nullptr, D3D_COMPILE_STANDARD_FILE_INCLUDE,
                                        "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &b1, &err)) && b1);
    if (err) { err->Release(); err = nullptr; }
    assert(SUCCEEDED(D3DCompileFromFile(hlslPath.c_str(), nullptr, D3D_COMPILE_STANDARD_FILE_INCLUDE,
                                        "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &b2, &err)) && b2);
    if (err) { err->Release(); err = nullptr; }
    assert(b1->GetBufferSize() == b2->GetBufferSize());
    assert(std::memcmp(b1->GetBufferPointer(), b2->GetBufferPointer(), b1->GetBufferSize()) == 0);
    b1->Release();
    b2->Release();
    auto shSt = sfs::GetShaderCacheStats();
    assert(shSt.misses >= 1 && shSt.hits >= 1);
    std::printf("[PASS] ShaderCache D3DCompileFromFile (hits=%llu, misses=%llu, saved=%llu B)\n",
                static_cast<unsigned long long>(shSt.hits),
                static_cast<unsigned long long>(shSt.misses),
                static_cast<unsigned long long>(shSt.savedBytes));

    // Phase 3b: Automatic vanilla.card bootstrap (including missing-root supplement)
    {
        const std::wstring bootSandbox = sandbox + L"\\Bootstrap";
        const std::wstring bootGameData = bootSandbox + L"\\GameData";
        const std::wstring bootModDir  = bootSandbox + L"\\ModA";
        const std::wstring bootCache   = bootSandbox + L"\\Cache";
        sfs::EnsureDirectoryTree(bootGameData + L"\\scripts");
        sfs::EnsureDirectoryTree(bootModDir + L"\\meshes");
        sfs::EnsureDirectoryTree(bootCache);
        CreateTextFile(bootGameData + L"\\scripts\\SKSE.pex", "pex");
        CreateTextFile(bootModDir + L"\\meshes\\ModFile.nif", "nif");

        sfs::g_cacheDir = bootCache;

        sfs::FingerprintResult bfp{};
        bfp.valid = true;
        bfp.mo2ModlistLoaded = true;
        bfp.detectedMo2Root = bootSandbox;
        bfp.layers.push_back(sfs::ModLayerInfo{ L"vanilla", bootGameData, { 0x1111ULL, 0x2222ULL }, true, false });
        bfp.layers.push_back(sfs::ModLayerInfo{ L"mod:ModA", bootModDir, { 0x3333ULL, 0x4444ULL }, false, false });

        // Simulate Launch #1 where only meshes\ was passively recorded (scripts\ omitted — SkyUI error code 7 repro)
        sfs::DirTable recorded;
        sfs::CachedDir cdMeshes;
        sfs::CachedEntry me{};
        me.name = L"ModFile.nif";
        me.nameLower = L"modfile.nif";
        cdMeshes.entries.push_back(me);
        cdMeshes.indexByLower.emplace(me.nameLower, 0u);
        recorded.dirs.emplace(L"meshes", std::move(cdMeshes));

        assert(sfs::BootstrapVanillaCardFromRecordedTable(bfp, recorded));

        sfs::IncrementalBuildStats bst{};
        std::shared_ptr<const sfs::DirTable> btbl;
        assert(sfs::BuildMergedDirTableIncremental(bfp, false, btbl, bst));
        assert(btbl->dirs.count(L"scripts") && btbl->dirs.at(L"scripts").indexByLower.count(L"skse.pex"));
        assert(btbl->dirs.count(L"meshes") && btbl->dirs.at(L"meshes").indexByLower.count(L"modfile.nif"));

        bfp.layers.pop_back();
        sfs::IncrementalBuildStats bst2{};
        std::shared_ptr<const sfs::DirTable> btbl2;
        assert(sfs::BuildMergedDirTableIncremental(bfp, false, btbl2, bst2));
        assert(btbl2->dirs.count(L"scripts") && btbl2->dirs.at(L"scripts").indexByLower.count(L"skse.pex"));
        assert(btbl2->dirs.count(L"meshes") == 0);
        std::printf("[PASS] Auto-Bootstrap vanilla.card isolation & missing-root supplement\n");
    }

    // Phase 3c: Undetected-MO2 & unreadable-modlist safety guards
    {
        sfs::FingerprintResult badFp{};
        badFp.valid = true;
        badFp.underUsvfs = true;
        badFp.unsafeToCache = true;
        badFp.detectedMo2Root.clear();
        assert(!sfs::InitDirCacheV2(badFp, false));
        assert(!sfs::GetDirCacheStats().loadedFromDisk);

        sfs::FingerprintResult badModlistFp{};
        badModlistFp.valid = true;
        badModlistFp.underUsvfs = true;
        badModlistFp.detectedMo2Root = sandbox;
        badModlistFp.mo2ModlistLoaded = false;
        badModlistFp.unsafeToCache = true;
        sfs::DirTable dummyTbl;
        assert(!sfs::InitDirCacheV2(badModlistFp, false));
        assert(!sfs::BootstrapVanillaCardFromRecordedTable(badModlistFp, dummyTbl));
        std::printf("[PASS] Undetected-MO2 & unreadable-modlist safety guards\n");
    }

    // Phase 3d: Qt-quoted ModOrganizer.ini parsing
    {
        const std::wstring mo2Sandbox = sandbox + L"\\MO2Quoted";
        const std::wstring modsDir    = mo2Sandbox + L"\\My Mods";
        const std::wstring profDir    = mo2Sandbox + L"\\profiles\\My Profile";
        sfs::EnsureDirectoryTree(modsDir + L"\\TestMod\\meshes");
        sfs::EnsureDirectoryTree(profDir);
        CreateTextFile(mo2Sandbox + L"\\ModOrganizer.ini",
            "[General]\n"
            "selected_profile=\"My Profile\"\n"
            "gamePath=\"D:/Fake Game\"\n"
            "[Settings]\n"
            "mod_directory=\"%BASE_DIR%/My Mods\"\n");
        CreateTextFile(profDir + L"\\modlist.txt", "+TestMod\n");

        std::wstring oldMo2 = sfs::g_cfg.mo2Root;
        sfs::g_cfg.mo2Root = mo2Sandbox;
        auto qfp = sfs::ComputeEnvironmentFingerprints();
        sfs::g_cfg.mo2Root = oldMo2;

        assert(qfp.valid);
        assert(qfp.detectedProfile == L"My Profile");
        assert(qfp.enabledModsChecked == 1);
        std::printf("[PASS] Qt-quoted ModOrganizer.ini parsing\n");
    }

    // Phase 3e: Non-MO2 UI/Vortex fingerprint sensitivity
    {
        std::wstring oldMo2 = sfs::g_cfg.mo2Root;
        sfs::g_cfg.mo2Root.clear();
        auto nfp1 = sfs::ComputeEnvironmentFingerprints();
        sfs::EnsureDirectoryTree(gameDir + L"Data\\interface\\exported");
        CreateTextFile(gameDir + L"Data\\interface\\exported\\quest_journal.swf", "swf");
        auto nfp2 = sfs::ComputeEnvironmentFingerprints();
        sfs::g_cfg.mo2Root = oldMo2;

        assert(nfp1.dirFingerprint.hi != nfp2.dirFingerprint.hi ||
               nfp1.dirFingerprint.lo != nfp2.dirFingerprint.lo);
        std::printf("[PASS] Non-MO2 UI/Vortex fingerprint sensitivity\n");
    }

    // Phase 3f: Optional DeepModScan (shallow vs deep multi-threaded)
    {
        const std::wstring mo2Deep = sandbox + L"\\MO2Deep";
        const std::wstring modsDir = mo2Deep + L"\\mods";
        const std::wstring profDir = mo2Deep + L"\\profiles\\Default";
        const std::wstring modADir = modsDir + L"\\ModA\\interface\\skyui\\sub";
        const std::wstring modBDir = modsDir + L"\\ModB\\meshes\\a\\b\\c\\d\\e\\f\\g";
        sfs::EnsureDirectoryTree(modADir);
        sfs::EnsureDirectoryTree(modBDir);
        sfs::EnsureDirectoryTree(profDir);
        CreateTextFile(modADir + L"\\item.swf", "swf");
        CreateTextFile(modBDir + L"\\deep.nif", "nif");
        CreateTextFile(mo2Deep + L"\\ModOrganizer.ini",
            "[General]\n"
            "selected_profile=Default\n"
            "[Settings]\n"
            "mod_directory=%BASE_DIR%/mods\n");
        CreateTextFile(profDir + L"\\modlist.txt", "+ModB\n+ModA\n");

        auto findLayerFp = [](const sfs::FingerprintResult& fp, const std::wstring& key) -> sfs::Hash128 {
            for (const auto& l : fp.layers) {
                if (l.key == key) return l.layerFp;
            }
            assert(false && "Expected layer key missing");
            return {};
        };

        std::wstring oldMo2 = sfs::g_cfg.mo2Root;
        bool oldDeep        = sfs::g_cfg.deepModScan;
        sfs::g_cfg.mo2Root  = mo2Deep;

        sfs::g_cfg.deepModScan = false;
        auto fpShallow1 = sfs::ComputeEnvironmentFingerprints();
        CreateTextFile(modADir + L"\\new_file.swf", "swf2");
        auto fpShallow2 = sfs::ComputeEnvironmentFingerprints();
        assert(findLayerFp(fpShallow1, L"mod:ModA") == findLayerFp(fpShallow2, L"mod:ModA"));

        sfs::g_cfg.deepModScan = true;
        auto fpDeep1 = sfs::ComputeEnvironmentFingerprints();
        assert(findLayerFp(fpDeep1, L"mod:ModA") != findLayerFp(fpShallow1, L"mod:ModA"));
        assert(findLayerFp(fpDeep1, L"mod:ModB") != findLayerFp(fpShallow1, L"mod:ModB"));

        CreateTextFile(modADir + L"\\another.swf", "swf3");
        CreateTextFile(modBDir + L"\\deep2.nif", "nif2");
        auto fpDeep2 = sfs::ComputeEnvironmentFingerprints();
        assert(findLayerFp(fpDeep1, L"mod:ModA") != findLayerFp(fpDeep2, L"mod:ModA"));
        assert(findLayerFp(fpDeep1, L"mod:ModB") != findLayerFp(fpDeep2, L"mod:ModB"));

        sfs::g_cfg.mo2Root     = oldMo2;
        sfs::g_cfg.deepModScan = oldDeep;
        std::printf("[PASS] DeepModScan shallow vs deep multi-threaded\n");
    }

    // Phase 3g: Non-MO2 runtime config ignore + active multi-threaded snapshot build
    {
        std::wstring oldMo2   = sfs::g_cfg.mo2Root;
        std::wstring oldCache = sfs::g_cacheDir;
        sfs::g_cfg.mo2Root.clear();
        sfs::g_cacheDir = sandbox + L"\\NonMo2Cache";
        sfs::EnsureDirectoryTree(sfs::g_cacheDir);
        sfs::EnsureDirectoryTree(gameDir + L"Data\\textures\\sub");
        sfs::EnsureDirectoryTree(gameDir + L"Data\\meshes\\sub");
        sfs::EnsureDirectoryTree(gameDir + L"Data\\interface\\exported");
        sfs::EnsureDirectoryTree(gameDir + L"Data\\scripts");
        CreateTextFile(gameDir + L"Data\\textures\\sub\\a.dds", "dds");
        CreateTextFile(gameDir + L"Data\\meshes\\sub\\a.nif", "nif");
        CreateTextFile(gameDir + L"Data\\scripts\\a.pex", "pex");

        // Prime NTFS directory entry timestamps before taking baseline fingerprint
        (void)sfs::ComputeEnvironmentFingerprints();
        Sleep(25);
        auto nfpA = sfs::ComputeEnvironmentFingerprints();
        CreateTextFile(gameDir + L"Data\\interface\\exported\\settings.json", "{\"a\":1}");
        CreateTextFile(gameDir + L"Data\\interface\\exported\\mod.ini", "[a]\nb=1\n");
        CreateTextFile(gameDir + L"Data\\interface\\exported\\debug.log", "log");
        CreateTextFile(gameDir + L"Data\\interface\\exported\\notes.txt", "txt");
        auto nfpB = sfs::ComputeEnvironmentFingerprints();
        assert(nfpA.dirFingerprint == nfpB.dirFingerprint);

        // Clean cache -> InitDirCacheV2 should actively scan on launch #1 and enter REPLAY MODE immediately
        assert(sfs::InitDirCacheV2(nfpB, false));
        auto st = sfs::GetDirCacheStats();
        assert(st.loadedFromDisk);
        assert(st.cachedDirCount >= 4);
        assert(GetFileAttributesW((sfs::g_cacheDir + L"\\SkyrimFastStart_DirCache.bin").c_str()) != INVALID_FILE_ATTRIBUTES);
        sfs::DeactivateDirCache();

        sfs::g_cfg.mo2Root = oldMo2;
        sfs::g_cacheDir    = oldCache;
        std::printf("[PASS] Non-MO2 runtime config ignore & active multi-threaded scan (dirs=%u)\n",
                    static_cast<unsigned>(st.cachedDirCount));
    }

    // Phase 3h: Auto deep-scan for output mods, UTF-8 DeepScanMods=, and non-MO2 OAR tracking
    {
        const std::wstring mo2Out = sandbox + L"\\MO2Out";
        const std::wstring modsDir = mo2Out + L"\\mods";
        const std::wstring profDir = mo2Out + L"\\profiles\\Default";
        const std::wstring bsDir   = modsDir + L"\\BodySlide Output\\meshes\\armor\\druid";
        const std::wstring regDir  = modsDir + L"\\RegularMod\\interface\\skyui\\sub";
        const std::wstring zhDir   = modsDir + L"\\\u6211\u7684\u8EAB\u5F62\\meshes\\armor\\a"; // 我的身形
        sfs::EnsureDirectoryTree(bsDir);
        sfs::EnsureDirectoryTree(regDir);
        sfs::EnsureDirectoryTree(zhDir);
        sfs::EnsureDirectoryTree(profDir);
        CreateTextFile(bsDir + L"\\body.nif", "nif");
        CreateTextFile(regDir + L"\\a.swf", "swf");
        CreateTextFile(zhDir + L"\\b.nif", "nif");
        CreateTextFile(mo2Out + L"\\ModOrganizer.ini",
            "[General]\n"
            "selected_profile=Default\n"
            "[Settings]\n"
            "mod_directory=%BASE_DIR%/mods\n");
        CreateTextFile(profDir + L"\\modlist.txt",
            "+\xE6\x88\x91\xE7\x9A\x84\xE8\xBA\xAB\xE5\xBD\xA2\n"
            "+BodySlide Output\n"
            "+RegularMod\n");

        const std::wstring testIni = sandbox + L"\\test_sfs.ini";
        CreateTextFile(testIni,
            "\xEF\xBB\xBF[General]\n"
            "DeepModScan=0\n"
            "DeepScanMods=\xE8\xBA\xAB\xE5\xBD\xA2\n");

        std::wstring oldMo2  = sfs::g_cfg.mo2Root;
        bool oldDeep         = sfs::g_cfg.deepModScan;
        auto oldCustom       = sfs::g_cfg.deepScanMods;
        std::wstring oldCache = sfs::g_cacheDir;

        sfs::LoadConfigFromIni(testIni);
        assert(!sfs::g_cfg.deepModScan);
        assert(sfs::g_cfg.deepScanMods.size() == 1);
        sfs::g_cfg.mo2Root = mo2Out;

        auto findLayerFp = [](const sfs::FingerprintResult& fp, const std::wstring& key) -> sfs::Hash128 {
            for (const auto& l : fp.layers) {
                if (l.key == key) return l.layerFp;
            }
            assert(false && "Expected layer key missing");
            return {};
        };

        Sleep(25);
        auto fp1 = sfs::ComputeEnvironmentFingerprints();
        CreateTextFile(bsDir + L"\\body2.nif", "nif2");
        CreateTextFile(zhDir + L"\\b2.nif", "nif2");
        CreateTextFile(regDir + L"\\a2.swf", "swf2");
        Sleep(25);
        auto fp2 = sfs::ComputeEnvironmentFingerprints();

        assert(findLayerFp(fp1, L"mod:BodySlide Output") != findLayerFp(fp2, L"mod:BodySlide Output"));
        assert(findLayerFp(fp1, L"mod:\u6211\u7684\u8EAB\u5F62") != findLayerFp(fp2, L"mod:\u6211\u7684\u8EAB\u5F62"));
        assert(findLayerFp(fp1, L"mod:RegularMod") == findLayerFp(fp2, L"mod:RegularMod"));

        // Non-MO2 OAR directory tracking with DeepModScan=0
        sfs::g_cfg.mo2Root.clear();
        const std::wstring oarPack = gameDir + L"Data\\meshes\\actors\\character\\animations\\OpenAnimationReplacer\\MyPack\\1000";
        sfs::EnsureDirectoryTree(oarPack);
        (void)sfs::ComputeEnvironmentFingerprints();
        Sleep(25);
        auto nOar1 = sfs::ComputeEnvironmentFingerprints();
        CreateTextFile(oarPack + L"\\idle.hkx", "hkx");
        Sleep(25);
        auto nOar2 = sfs::ComputeEnvironmentFingerprints();
        assert(nOar1.dirFingerprint != nOar2.dirFingerprint);

        sfs::g_cfg.mo2Root      = oldMo2;
        sfs::g_cfg.deepModScan  = oldDeep;
        sfs::g_cfg.deepScanMods = oldCustom;
        sfs::g_cacheDir         = oldCache;
        std::printf("[PASS] Auto deep-scan output mods, UTF-8 DeepScanMods=, and non-MO2 OAR tracking\n");
    }

    // Phase 3i: v1.0.7 outer-quoted "@ByteArray(...)", ModCard v3 deep-subdir invalidation, and ForceRebuild auto-reset
    {
        const std::wstring v107Dir = sandbox + L"\\V107";
        const std::wstring modsDir = v107Dir + L"\\mods";
        const std::wstring profDir = v107Dir + L"\\profiles\\Profile Space";
        const std::wstring modADir = modsDir + L"\\Mod A";
        const std::wstring cache107 = v107Dir + L"\\Cache";
        sfs::EnsureDirectoryTree(modADir + L"\\meshes\\sub1\\sub2");
        sfs::EnsureDirectoryTree(profDir);
        sfs::EnsureDirectoryTree(cache107);
        CreateTextFile(modADir + L"\\meshes\\sub1\\sub2\\old.nif", "old");
        CreateTextFile(profDir + L"\\modlist.txt", "+Mod A\n");
        CreateTextFile(v107Dir + L"\\ModOrganizer.ini",
            "[General]\n"
            "selected_profile=\"@ByteArray(Profile Space)\"\n"
            "[Settings]\n"
            "mod_directory=\"%BASE_DIR%/mods\"\n");

        std::wstring oldMo2   = sfs::g_cfg.mo2Root;
        bool oldDeep          = sfs::g_cfg.deepModScan;
        std::wstring oldCache = sfs::g_cacheDir;
        std::wstring oldIni   = sfs::g_iniPath;

        sfs::g_cfg.mo2Root     = v107Dir;
        sfs::g_cfg.deepModScan = false;
        sfs::g_cacheDir        = cache107;

        auto fp1 = sfs::ComputeEnvironmentFingerprints();
        assert(fp1.valid && fp1.mo2ModlistLoaded && !fp1.unsafeToCache);
        assert(fp1.detectedProfile == L"Profile Space");
        assert(fp1.enabledModsChecked == 1);

        sfs::IncrementalBuildStats st1{};
        std::shared_ptr<const sfs::DirTable> tbl1;
        assert(sfs::BuildMergedDirTableIncremental(fp1, true, tbl1, st1));
        assert(tbl1->dirs.count(L"meshes\\sub1\\sub2") &&
               tbl1->dirs.at(L"meshes\\sub1\\sub2").indexByLower.count(L"old.nif"));
        tbl1.reset();

        Sleep(30);
        CreateTextFile(modADir + L"\\meshes\\sub1\\sub2\\new.nif", "new");
        auto fp2 = sfs::ComputeEnvironmentFingerprints();
        sfs::IncrementalBuildStats st2{};
        std::shared_ptr<const sfs::DirTable> tbl2;
        assert(sfs::BuildMergedDirTableIncremental(fp2, false, tbl2, st2));
        assert(st2.cardsRebuilt == 1);
        assert(tbl2->dirs.count(L"meshes\\sub1\\sub2") &&
               tbl2->dirs.at(L"meshes\\sub1\\sub2").indexByLower.count(L"new.nif"));
        tbl2.reset();

        const std::wstring testIni = v107Dir + L"\\SkyrimFastStart.ini";
        const std::string iniContent =
            "\xEF\xBB\xBF[General]\r\n"
            "; 中文注释保持不变\r\n"
            "EnableDirCache=1\r\n"
            "ForceRebuild=1 ; inline comment\r\n"
            "LogLevel=2\r\n";
        CreateTextFile(testIni, iniContent.c_str());
        sfs::g_iniPath = testIni;
        assert(sfs::ResetForceRebuildInIni());
        assert(sfs::ReadIniValueUtf8(testIni, "General", "ForceRebuild") == L"0 ; inline comment");
        assert(sfs::ReadIniValueUtf8(testIni, "General", "EnableDirCache") == L"1");
        assert(sfs::ReadIniValueUtf8(testIni, "General", "LogLevel") == L"2");
        {
            std::string updated;
            HANDLE hi = CreateFileW(testIni.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            assert(hi != INVALID_HANDLE_VALUE);
            DWORD sz = GetFileSize(hi, nullptr);
            updated.resize(sz);
            DWORD got = 0;
            assert(ReadFile(hi, updated.data(), sz, &got, nullptr) && got == sz);
            CloseHandle(hi);
            assert(updated.compare(0, 3, "\xEF\xBB\xBF") == 0);
            assert(updated.find("; 中文注释保持不变") != std::string::npos);
            assert(updated.find("ForceRebuild=0 ; inline comment\r\n") != std::string::npos);
        }

        const std::wstring orphanCard = cache107 + L"\\ModCards\\orphan_old_mod.card";
        const std::wstring dummySnap  = cache107 + L"\\SkyrimFastStart_DirCache.bin";
        CreateTextFile(orphanCard, "orphan");
        CreateTextFile(dummySnap, "dummy");
        assert(GetFileAttributesW(orphanCard.c_str()) != INVALID_FILE_ATTRIBUTES);
        const std::uint32_t cleared = sfs::ClearModCardsCache();
        assert(cleared >= 2);
        assert(GetFileAttributesW(orphanCard.c_str()) == INVALID_FILE_ATTRIBUTES);

        sfs::IncrementalBuildStats st3{};
        std::shared_ptr<const sfs::DirTable> tbl3;
        assert(sfs::BuildMergedDirTableIncremental(fp2, true, tbl3, st3));
        assert(st3.cardsRebuilt == st3.totalLayers && st3.cardsReused == 0);
        tbl3.reset();

        sfs::g_cfg.mo2Root     = oldMo2;
        sfs::g_cfg.deepModScan = oldDeep;
        sfs::g_cacheDir        = oldCache;
        sfs::g_iniPath         = oldIni;
        std::printf("[PASS] v1.0.7 outer-quoted @ByteArray, ModCard v3 deep-subdir invalidation & ForceRebuild auto-reset\n");
    }

    // Phase 4 (optional): Benchmark against a real MO2 setup when env vars are provided
    const std::wstring envMo2  = GetEnvW(L"SFS_TEST_MO2_ROOT");
    const std::wstring envGame = GetEnvW(L"SFS_TEST_GAME_DIR");
    if (!envMo2.empty() && !envGame.empty()) {
        sfs::g_gameDir     = envGame;
        if (sfs::g_gameDir.back() != L'\\' && sfs::g_gameDir.back() != L'/') sfs::g_gameDir.push_back(L'\\');
        sfs::g_cfg.mo2Root = envMo2;
        sfs::g_cacheDir    = sandbox + L"\\BenchCache";
        sfs::EnsureDirectoryTree(sfs::g_cacheDir);

        auto fpReal = sfs::ComputeEnvironmentFingerprints();
        assert(fpReal.valid);
        std::printf("[PASS] Real MO2 Fingerprint: %llu ms | enabledMods=%u | layers=%zu | shaderFiles=%u\n",
                    static_cast<unsigned long long>(fpReal.elapsedMs),
                    static_cast<unsigned>(fpReal.enabledModsChecked),
                    fpReal.layers.size(),
                    static_cast<unsigned>(fpReal.shaderFilesHashed));

        sfs::IncrementalBuildStats stCold{};
        std::shared_ptr<const sfs::DirTable> tblCold;
        assert(sfs::BuildMergedDirTableIncremental(fpReal, true, tblCold, stCold));
        std::printf("[PASS] Cold Build: layers=%u | rebuilt=%u | dirs=%u | entries=%u | scanLoad=%llu ms | merge=%llu ms\n",
                    stCold.totalLayers, stCold.cardsRebuilt, stCold.mergedDirs, stCold.mergedEntries,
                    static_cast<unsigned long long>(stCold.scanLoadMs),
                    static_cast<unsigned long long>(stCold.mergeMs));
        tblCold.reset();

        if (fpReal.layers.size() > 2) {
            auto fpReorder = fpReal;
            std::swap(fpReorder.layers[1], fpReorder.layers[fpReorder.layers.size() - 1]);
            sfs::IncrementalBuildStats stReorder{};
            std::shared_ptr<const sfs::DirTable> tblReorder;
            assert(sfs::BuildMergedDirTableIncremental(fpReorder, false, tblReorder, stReorder));
            assert(stReorder.cardsRebuilt == 0 && stReorder.cardsReused == stReorder.totalLayers);
            std::printf("[PASS] Reorder Test: reused=%u | rebuilt=%u | scanLoad=%llu ms | merge=%llu ms\n",
                        stReorder.cardsReused, stReorder.cardsRebuilt,
                        static_cast<unsigned long long>(stReorder.scanLoadMs),
                        static_cast<unsigned long long>(stReorder.mergeMs));
            tblReorder.reset();

            auto fpSingle = fpReal;
            fpSingle.layers[1].layerFp.lo ^= 1ULL;
            sfs::IncrementalBuildStats stSingle{};
            std::shared_ptr<const sfs::DirTable> tblSingle;
            assert(sfs::BuildMergedDirTableIncremental(fpSingle, false, tblSingle, stSingle));
            assert(stSingle.cardsRebuilt == 1 && stSingle.cardsReused == stSingle.totalLayers - 1);
            std::printf("[PASS] Single-Mod Update Test: reused=%u | rebuilt=%u | scanLoad=%llu ms | merge=%llu ms\n",
                        stSingle.cardsReused, stSingle.cardsRebuilt,
                        static_cast<unsigned long long>(stSingle.scanLoadMs),
                        static_cast<unsigned long long>(stSingle.mergeMs));
        }
    } else {
        std::printf("[SKIP] Optional real MO2 benchmark (set SFS_TEST_MO2_ROOT and SFS_TEST_GAME_DIR to run)\n");
    }

    std::filesystem::remove_all(sandbox, ec);
    std::printf("=== ALL TESTS PASSED! ===\n");
    return 0;
}
