<div align="center">

![SkyrimFastStart](assets/banner.jpg)

# SkyrimFastStart

[![English](https://img.shields.io/badge/Language-English-4A5568?style=flat-square)](README.md)
[![简体中文](https://img.shields.io/badge/语言-简体中文-00B4D8?style=flat-square)](README_zh.md)

</div>

轻量级 SKSE 启动加速插件：**为每个 MOD 单独建立独立缓存卡片**，显著加快 Skyrim SE（1.5.97）、AE（1.6.x & 1.7.x）与 VR 启动速度——无需打包 BSA，不修改任何现有 MOD。

## 工作原理

不再把所有 MOD 塞进同一份脆弱的总缓存，而是每个 MOD 各自独立缓存：

- **按 MOD 增量目录缓存（`ModCards`）** — 仅缓存 `textures`、`meshes`、`interface`、`music`、`sound`、`scripts`、`grass`、`strings` 的文件名清单（绝不缓存文件内容），同时加速游戏零散文件扫描与 Open Animation Replacer（OAR）。
  - **调换排序 / 取消勾选 / 切换 MO2 档案：** `0` 次重扫（内存重新叠顺序仅 ~0.1–0.3 秒）。
  - **新增或更新 MOD：** **只重扫改动的那 1 个 MOD**，其余卡片全部复用。每张卡片还会核对其记录的全部子文件夹修改时间（`ModCard v3`），即使在已有 MOD 的深层子目录增删文件，也会自动精准重扫那 1 个 MOD。
  - **首次启动自动初始化：** MO2 下自动生成 `vanilla.card` 与所有已启用 MOD 卡片。
  - **安全退场：** 进主菜单（`kDataLoaded`）后自动关闭目录缓存并释放内存，不碰 DLL、ESP/ESM/ESL、INI 与存档。
- **解耦的着色器缓存（`ShaderCache`）** — 在 `d3dcompiler_47.dll` 层兜底缓存未自带硬盘缓存的 HLSL/D3D 特效编译结果。指纹仅绑定含 `Shaders\` 的画质 MOD，增删其他 MOD 不会误清缓存。

## 兼容与前置

- **兼容游戏版本：** **Skyrim SE（1.5.97）、AE（1.6.x & 1.7.x）与 VR**。
- **前置：** **SKSE64**（VR 版为 **SKSEVR**）。
- **可选：** Engine Fixes。
- **管理器：** 自动识别 MO2 **便携版**、**全局版**（`%LOCALAPPDATA%\ModOrganizer\`）及自定义 `mod_directory` / `overwrite_directory` / `profiles_directory`（支持中文路径与文件名）；Vortex / NMM / Wrye Bash 或手动安装自动启用多线程单快照模式（变动后约 1–3 秒重建）。

## 安装&使用

1. 在 [Releases](../../releases) 下载 `SkyrimFastStart_v1.0.7.zip`，作为普通 MOD 安装并启用。
2. 启动两次游戏：第 1 次建立缓存，第 2 次启动后能更快加载启动速度。

## 配置说明

配置文件：`SKSE\Plugins\SkyrimFastStart.ini`（默认即可直接使用）：

| 配置项 | 默认值 | 说明 |
| :--- | :---: | :--- |
| `EnableDirCache` | `1` | 按 MOD 目录缓存开关（`1` / `0`） |
| `EnableShaderCache` | `1` | 着色器编译硬盘缓存开关（`1` / `0`） |
| `DisableDirCacheAtDataLoaded` | `1` | 进主菜单后关闭目录缓存（推荐 `1`） |
| `DeepModScan` | `0` | 多线程深度递归扫描已启用 MO2 MOD 子文件夹，检测直接手改 MOD 内部文件（`0` 关/最快，`1` 开） |
| `DeepScanMods` | *(留空)* | 仅限 MO2：逗号分隔的 MOD 文件夹关键词，即使 `DeepModScan=0` 也始终深层扫描（支持中文；已自动内置 `Output`/`BodySlide`/`Nemesis`/`Pandora`/`FNIS`/`Synthesis`/`DynDOLOD`/`xLODGen`） |
| `ForceRebuild` | `0` | 设为 `1` 强制重建一次缓存（进入主菜单后自动重置回 `0`） |
| `LogLevel` | `1` | `0` 关 / `1` 摘要 / `2` 详细 |
| `CacheDir` | *(留空)* | 默认 `%LOCALAPPDATA%\SkyrimFastStart`，**切勿**设为 MO2 的 `overwrite` 或 `mods` 目录 |
| `LogDir` | *(留空)* | 默认 SE/VR 各自 SKSE 日志目录；填 `overwrite` 输出至 MO2 `overwrite\SKSE\Plugins`，也可填自定义路径 |
| `MO2Root` | *(留空)* | 自动识别，一般无需填写 |

日志文件：`Documents\My Games\Skyrim Special Edition\SKSE\SkyrimFastStart.log`（VR 版自动写入 `Skyrim VR\SKSE\SkyrimFastStart.log`，或你自定义的 `LogDir`）。

> **提示：** 清空或重编 Community Shaders 着色器时，建议先临时将 `SkyrimFastStart.ini` 中的 `EnableShaderCache` 设为 `0`，待编译完成后再改回 `1`。

## 手动清理缓存

已取消勾选 MOD 的卡片会保留以便切档案或重新勾选时秒用。如需清理旧缓存：

1. 关闭游戏，打开 `%LOCALAPPDATA%\SkyrimFastStart`（或你自定义的 `CacheDir`）。
2. 按需删除即可，**不会影响存档或任何 MOD 文件**：
   - 删整个文件夹 → 彻底重置（下次启动自动重建）。
   - 只删 `ModCards\` → 清理已卸载 MOD 的旧卡片（约 1 秒重建）。
   - 只删 `ShaderCache\` → 清理旧着色器缓存（大版本更新 Community Shaders 后推荐）。

## 从源码构建

需要 Windows、Visual Studio 2022（x64 C++ 生成工具）与 Python 3（打包用）。MinHook 已内置于 `external/minhook`。

```bat
build.cmd
build\test_hooks.exe
python build_release.py
```

*（如未自动找到 `vcvars64.bat`，请先设置环境变量 `VCVARS64`。）*

## 致谢

- 特别感谢 **FrozenFirebrand** 贡献多线程深层 MOD 扫描选项（`DeepModScan`）。

## 开源协议

[MIT License](LICENSE)。使用 [MinHook](https://github.com/TsudaKageyu/minhook)（BSD 2-Clause，见 `external/minhook/LICENSE.txt`）。
