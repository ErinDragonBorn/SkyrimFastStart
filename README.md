<div align="center">

![SkyrimFastStart](assets/banner.jpg)

# SkyrimFastStart

[![English](https://img.shields.io/badge/Language-English-00B4D8?style=flat-square)](README.md)
[![简体中文](https://img.shields.io/badge/语言-简体中文-4A5568?style=flat-square)](README_zh.md)

</div>

A lightweight SKSE plugin that speeds up Skyrim SE (1.5.97), AE (1.6.x & 1.7.x), and VR startup by building **an independent cache card for every single mod** — no BSA packing, no edits to your mods.

## How It Works

Instead of dumping your whole load order into one fragile cache, SkyrimFastStart caches each mod separately:

- **Per-Mod Incremental Cache (`ModCards`)** — Stores filename listings (never file contents) for `textures`, `meshes`, `interface`, `music`, `sound`, `scripts`, `grass`, and `strings`, accelerating both Skyrim's loose-file scan and Open Animation Replacer (OAR).
  - **Reorder / disable / switch MO2 profiles:** `0` rescans (~0.1–0.3s in-memory re-merge).
  - **Add or update a mod:** rescans **only that one mod**; every other cached card stays untouched. Each card also verifies all its recorded subdirectory timestamps (`ModCard v3`) so files added/removed deep inside an existing mod trigger an automatic single-mod rebuild.
  - **First launch auto-setup:** automatically builds `vanilla.card` and all enabled mod cards on MO2.
  - **Safe exit:** turns off the directory cache and frees memory once the main menu loads (`kDataLoaded`). Never touches DLLs, ESP/ESM/ESL files, INIs, or saves.
- **Decoupled Shader Cache (`ShaderCache`)** — Disk-caches uncached HLSL/D3D shader compilations at the `d3dcompiler_47.dll` level. Only tracks mods with a `Shaders\` folder, so non-shader mod changes never wipe it.

## Compatibility & Requirements

- **Supported Versions:** **Skyrim SE (1.5.97), AE (1.6.x & 1.7.x), and VR**.
- **Requirement:** **SKSE64** (or **SKSEVR** for Skyrim VR).
- **Optional:** Engine Fixes.
- **Mod Managers:** Auto-detects MO2 **portable**, **global** (`%LOCALAPPDATA%\ModOrganizer\`), and custom `mod_directory` / `overwrite_directory` / `profiles_directory` paths (supports Chinese / non-ASCII paths and filenames). Vortex / NMM / Wrye Bash / manual installs automatically use a fast multi-threaded snapshot cache (~1–3s rebuild on mod changes).

## Installation & Usage

1. Download `SkyrimFastStart_v1.0.7.zip` from [Releases](../../releases) and install it as a regular mod.
2. Launch Skyrim twice — launch #1 builds the cache, launch #2 starts up faster.

## Configuration

Edit `SKSE\Plugins\SkyrimFastStart.ini` (defaults work out of the box):

| Key | Default | Description |
| :--- | :---: | :--- |
| `EnableDirCache` | `1` | Enable per-mod directory cache (`1` / `0`) |
| `EnableShaderCache` | `1` | Enable shader compilation disk cache (`1` / `0`) |
| `DisableDirCacheAtDataLoaded` | `1` | Disable directory cache at main menu (`1` recommended) |
| `DeepModScan` | `0` | Multi-threaded deep scan of all enabled MO2 mod subfolders to detect manual in-place file edits (`0` off/fast, `1` on) |
| `DeepScanMods` | *(empty)* | MO2 only: comma-separated mod folder keywords to always deep-scan even when `DeepModScan=0` (common output mods like `Output`, `BodySlide`, `Nemesis`, `Pandora`, `FNIS`, `Synthesis`, `DynDOLOD`, `xLODGen` are auto-detected) |
| `ForceRebuild` | `0` | Set `1` to force a one-time full rebuild (automatically resets to `0` after loading into the main menu) |
| `LogLevel` | `1` | `0` Off / `1` Summary / `2` Verbose |
| `CacheDir` | *(empty)* | Defaults to `%LOCALAPPDATA%\SkyrimFastStart`. **Do not** point this at MO2 `overwrite` or `mods`. |
| `LogDir` | *(empty)* | Defaults to SE/VR SKSE log folder. Set `overwrite` for MO2 `overwrite\SKSE\Plugins`, or any custom folder. |
| `MO2Root` | *(empty)* | Auto-detected; override only if needed |

Log file: `Documents\My Games\Skyrim Special Edition\SKSE\SkyrimFastStart.log` (or `Skyrim VR\SKSE\SkyrimFastStart.log` for VR, or your custom `LogDir`).

> **Tip:** If you run into any issues while rebuilding Community Shaders shaders (or toggling CS features), temporarily set `EnableShaderCache=0` in `SkyrimFastStart.ini`, let shaders finish compiling once, then set it back to `1`.

## Manual Cache Cleanup

Disabled mod cards are kept so switching profiles or re-enabling mods is instant. To clean up old cache files:

1. Close Skyrim and open `%LOCALAPPDATA%\SkyrimFastStart` (or your custom `CacheDir`).
2. Delete what you want to reset — **saves and mods are never affected**:
   - Entire folder → full cache reset (rebuilt automatically on next launch).
   - `ModCards\` only → drop unused cards from uninstalled mods (~1s rebuild).
   - `ShaderCache\` only → clear old shader bytecode (recommended after major Community Shaders updates).

## Build from Source

Requires Windows, Visual Studio 2022 (x64 C++ Build Tools), and Python 3 (for zip packaging). MinHook is vendored in `external/minhook`.

```bat
build.cmd
build\test_hooks.exe
python build_release.py
```

*(Set `VCVARS64` if `build.cmd` cannot auto-locate `vcvars64.bat`.)*

## Credits

- Special thanks to **FrozenFirebrand** for contributing the multi-threaded deep mod scan option (`DeepModScan`).

## License

[MIT License](LICENSE). Uses [MinHook](https://github.com/TsudaKageyu/minhook) (BSD 2-Clause, see `external/minhook/LICENSE.txt`).
