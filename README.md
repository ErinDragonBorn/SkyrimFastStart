# SkyrimFastStart v1.0.0

一个轻量级的 **Skyrim SE / AE 通用 SKSE 启动加速插件**。在不把 MOD 打包成 BSA、不修改任何现有 MOD 文件的前提下，通过**按 MOD 独立分块的硬盘目录缓存**与**显卡着色器编译硬盘缓存**，大幅缩短大型整合包的启动时间。

---

## 功能简介

1. **按 MOD 独立增量的目录快照缓存（`ModCards`）**
   - 缓存 `textures`、`meshes`、`interface`、`music`、`sound`、`scripts`、`grass`、`strings` 这 8 个资源目录的**文件名清单**（**绝不缓存文件内容**，游戏实际读取的永远是硬盘里的最新文件）。
   - 同时加速**游戏本体的零散文件扫描**与 **OAR 动画目录扫描**。
   - **增量更新，互不牵连**：
     - 调换 MOD 排序 / 取消勾选 / 切换 MO2 配置档案：**0 次重扫**，直接在内存里按新顺序重新叠加（通常 ~0.1–0.3 秒）。
     - 新增或更新某个 MOD：**只重扫改动的那 1 个 MOD**，其他几百个 MOD 直接复用旧卡片。
     - 首次在 MO2 中运行会自动完成 `vanilla.card`（游戏本体 `Data` 目录底纸）与所有启用 MOD 的建卡，第二次起自动进入全量增量模式。
   - **安全退场**：进入主菜单（`kDataLoaded`）后自动关闭目录缓存并释放内存，游戏内读档、捏脸、热重载等 100% 直连系统。
   - **不碰敏感文件**：完全不拦截 `SKSE/Plugins/`（所有 DLL）、根目录 `.esp/.esm/.esl`、`.ini` 和存档。

2. **解耦的着色器编译硬盘缓存（`ShaderCache`）**
   - 在系统 `d3dcompiler_47.dll` 编译层兜底，将未自带硬盘缓存的后期特效等编译结果持久化到硬盘。
   - 指纹**仅**与包含 `Shaders\` 目录的画质 MOD 绑定，平时增删服装/动作/NPC MOD **不会误清空特效缓存**。

---

## 兼容版本与前置需求

- **游戏版本**：**单一 DLL 通吃 Skyrim SE 1.5.97 与 AE 1.6.x 全版本**（导出标准 `SKSEPlugin_Version`，不依赖游戏内部地址偏移）。
- **唯一硬前置**：**SKSE64**（**不需要** Address Library 地址库，**不需要**额外安装 VC++ 运行库，已静态链接）。
- **可选配合**：若已安装 Engine Fixes Part 2（`d3dx9_42.dll` 预加载器），会借助 `SkyrimFastStart_preload.txt` 更早启动；未安装也可正常运行。
- **管理器支持**：
  - 自动识别 **MO2 便携版**、**MO2 全局版**（`%LOCALAPPDATA%\ModOrganizer\`）以及 `ModOrganizer.ini` 中的自定义 `mod_directory` / `overwrite_directory` / `profiles_directory`（支持中文路径和中文配置名）。
  - Vortex 或手动安装用户自动使用通用快照模式（`SkyrimFastStart_DirCache.bin`），同样享受完整加速。

---

## 安装方法

1. 在 [Releases](../../releases) 下载 `SkyrimFastStart_v1.0.0.zip`，使用 MO2 / Vortex 作为普通 MOD 安装并勾选启用。
2. 无需额外操作，**第 1 次启动**会在进主菜单时自动建立缓存，**第 2 次启动**开始享受完整加速。
3. （可选）如果此前装过 `hkyss OAR Scan Cache`，可以取消勾选以免重复扫描。

---

## 配置说明

配置文件位置：`SKSE\Plugins\SkyrimFastStart.ini`（默认开箱即用，一般无需修改）：

| 配置项 | 默认值 | 说明 |
| :--- | :---: | :--- |
| `EnableDirCache` | `1` | 目录快照缓存开关（`1` 开 / `0` 关） |
| `EnableShaderCache` | `1` | 着色器编译缓存开关（`1` 开 / `0` 关） |
| `DisableDirCacheAtDataLoaded` | `1` | 进主菜单后自动关闭目录缓存并释放内存（推荐保持 `1`） |
| `ForceRebuild` | `0` | 设为 `1` 可强制重建一次缓存（平时保持 `0`） |
| `LogLevel` | `1` | 日志等级（`0` 关 / `1` 正常统计 / `2` 详细调试） |
| `CacheDir` | *(留空)* | 缓存目录；留空默认存放在 `%LOCALAPPDATA%\SkyrimFastStart`（例如可改为 `F:\SkyrimFastStartCache`） |
| `MO2Root` | *(留空)* | MO2 根目录；留空自动识别 |

> **不要**把 `CacheDir` 设为 MO2 的 `overwrite` 或 `mods` 目录，以免大量缓存文件拖慢 MO2 挂载并污染 `overwrite`。

日志文件位置：`Documents\My Games\Skyrim Special Edition\SKSE\SkyrimFastStart.log`

---

## 如何手动清理缓存

因为本插件会保留已取消勾选 MOD 的小卡片（方便切换配置档案或重新勾选时直接复用），长期卸载大量 MOD 或大版本升级着色器后，可以按需手动清理：

1. **默认缓存位置**：
   打开文件资源管理器，在地址栏输入并回车：
   ```text
   %LOCALAPPDATA%\SkyrimFastStart
   ```
   （如果你在 `SkyrimFastStart.ini` 里自定义了 `CacheDir`，请打开你设置的那个目录。）

2. **按需删除**：
   - **彻底重置全部缓存**：关闭游戏后，直接删除整个 `SkyrimFastStart` 文件夹即可。下次启动会自动重新生成一份干净的缓存。
   - **只清掉已卸载 MOD 的旧卡片**：只删除里面的 `ModCards` 文件夹（下次启动约 1 秒重建）。
   - **只清掉旧着色器缓存**：只删除里面的 `ShaderCache` 文件夹（大版本更新 Community Shaders 后推荐清理一次）。

> **提示**：清理缓存**绝不会影响你的存档、MOD 文件或任何游戏配置**，放心删除即可。

---

## 从源码构建

环境要求：Windows + Visual Studio 2022（含 C++ x64 生成工具）+ Python 3（仅打包用）。项目已内置精简版 MinHook 源码，无需额外拉取依赖。

```bat
build.cmd
build\test_hooks.exe
python build_release.py
```

- 编译产物：`build\SkyrimFastStart.dll`
- 发布压缩包：`release\SkyrimFastStart_v1.0.0.zip`

*(若 `build.cmd` 未自动找到 `vcvars64.bat`，可在执行前设置环境变量 `VCVARS64` 指向其完整路径，或直接在 x64 Native Tools Command Prompt 中运行。)*

---

## 常见问题

- **更新/替换了某个 MOD，需要手动清缓存吗？**
  不需要。只要是通过 MO2 替换/合并/更新 MOD，插件启动时会自动检测到指纹变化并只重扫那 1 个 MOD，覆盖掉老卡片。
- **只在深层子文件夹里手动塞进了以前没有的新文件名，怎么办？**
  因为 Windows 不会把深层目录的修改时间传到最外层 MOD 文件夹，此时删除 `ModCards` 文件夹（或临时把 INI 里的 `ForceRebuild=1`）启动一次即可刷新。
- **修改已有文件的内容（比如改了 `.esp`、`.ini`、贴图、脚本内容）呢？**
  完全不受影响，直接生效——插件只缓存文件名列表，不缓存文件内容。
- **会漏加载 DLL 或脚本导致 CTD 吗？**
  不会。DLL 和 ESP 完全不经过本插件；`ModCards` 仅覆盖 8 个纯资源目录且进主菜单即退场。

---

## 开源许可

本项目采用 [MIT License](LICENSE) 开源协议，使用了 [MinHook](https://github.com/TsudaKageyu/minhook)（BSD 2-Clause，许可文件位于 `external/minhook/LICENSE.txt`）进行 Win32 API 挂钩。
