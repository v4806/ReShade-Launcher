# ReShade Launcher 开发、构建与打包说明

本文档面向开发者、维护者和发布者，说明项目的主要开发思路、功能模块、目录结构，以及构建、测试、资源生成和发布步骤。代码行为以仓库中的第一方 C++ 源码为准。

## 1. 项目定位

ReShade Launcher 是一个面向 Windows 的 ReShade、XXMI 和 Mod 启动器，主程序使用 C++20、Win32、Direct2D、DirectWrite 和 WIC 实现。它的核心目标不是修改游戏文件，而是：

1. 管理每个游戏的启动配置。
2. 启动游戏或启动器进程。
3. 按配置向目标进程注入 `ReShade64.dll`、Mod 加载器或其他 DLL。
4. 管理 ReShade Presets、Shader 包和 3DMigoto Mod。
5. 通过 GitHub Release 检查和安装更新。
6. 在游戏退出后清理启动链和预启动进程，尽量不留下后台进程。

项目同时提供正常 GUI 版本、带日志的 Debug 版本和独立更新器，三者共享大部分 C++ 代码。

## 2. 开发思路

### 2.1 配置数据与程序逻辑分离

启动配置保存为 `launch_config/*.json`。启动器不把游戏路径、DLL 列表、注入方式等写死在代码中，而是每次启动时读取配置并转换为一个 `InjectionPlan`。

这样做的直接好处是：

- 同一个程序可以支持 XXMI、内置加载器、普通 ReShade 和自定义 DLL 四种模式。
- 用户可以手工编辑配置，或用配置编辑器修改。
- 启动失败时可以先检查配置，而不必重新编译程序。

### 2.2 启动进程统一使用进程绑定

启动器优先通过 Windows Job Object 管理一次启动产生的进程：

- 预启动命令和游戏进程加入同一个 Job。
- 游戏退出后终止 Job，清理子进程。
- 启动器崩溃或退出时，`JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE` 也能兜底清理。
- 注入目标尽量绑定到本次启动产生的新 PID，而不是只根据 EXE 同名进程猜测。

### 2.3 注入方式分为 DIRECT 和 HOOK

- DIRECT：创建挂起进程后，通过 `3dmloader.dll!Inject` 注入指定 DLL，适合普通游戏、ReShade 和自定义 DLL。
- HOOK：创建 PID 绑定的 CBT Hook，让目标进程自行加载 `d3d11.dll`，适合 XXMI/3DMigoto 场景。

HOOK 只允许 `launch_program` 和 `target_program` 指向同一个可执行文件。启动器到子游戏的链式启动使用 DIRECT，因为目标 PID 只有在启动后才确定。

### 2.4 资源和用户数据分离

程序会把以下内容视为用户数据，升级时不应覆盖：

- `launch_config/`
- `custom_data/`
- `ReShade/reshade_config/`
- `ReShade/Presets/`
- `ReShade/reshade_shaders/`
- `MOD_loader/**/Mods/`
- `MOD_loader/**/d3dx_user.ini`
- `shader-packs/full.zip`（完整 Shader 缓存）

内置 Mod 加载器和完整 Shader 包通过版本化资源按需下载。下载完成后必须校验大小和 SHA-256，再解压或安装。

### 2.5 重要操作尽量可恢复

文件写入使用临时文件加原子替换。Shader 切换使用 staging、rollback 和 state 文件组成的简易事务，失败时尽量恢复旧 Shader 目录。更新器在安装前备份程序文件，安装失败时恢复旧版本。

## 3. 代码结构

| 路径 | 职责 |
|---|---|
| `src/main.cpp` | 程序入口、DPI/COM/控件初始化 |
| `src/core/common.*` | UTF-8/UTF-16、JSON、原子写入、SHA-256、翻译、AppData、配置档案 |
| `src/core/diagnostics.*` | Debug 日志、异常日志、日志轮转 |
| `src/game/game.*` | 启动规划、DLL 注入、Job Object、进程树、Mod 加载器、Shader 管理 |
| `src/ui/main_window.*` | 主窗口、Direct2D UI、托盘、启动按钮和菜单 |
| `src/ui/dialogs.*` | 配置编辑器、帮助、确认/错误对话框、文件选择器 |
| `src/ui/overlay_window.*` | 子窗口式浮层、进度框、DPI 和遮罩处理 |
| `src/ui/update_ui.cpp` | 更新检查、下载进度、完整 Shader 包下载 |
| `src/update/update_client.*` | GitHub Release API、版本比较、下载和校验 |
| `src/updater/main.cpp` | 备份、静默安装、失败回滚、重启 |
| `native/3dmloader/` | 适配后的 3DMigoto/XXMI 注入器源码和许可证 |
| `tests/` | C++ 核心测试、Python 打包工具测试、原生注入测试目标 |
| `tools/` | 构建、资源生成、发布和在线校验脚本 |
| `packaging/` | Inno Setup 安装器脚本和安装引导文件 |
| `ReShade/` | ReShade DLL、源 Shader、纹理、Preset 和音效 |
| `MOD_loader/` | 内置 Mod 加载器源目录 |
| `mod-loaders/` | 构建生成的按需下载加载器 ZIP |
| `shader-packs/` | 完整 Shader 分片、描述文件和清单 |

### 3.1 不再使用的旧目录

`reshade_launcher/` 中只有旧的 Python 字节码缓存，不参与当前 C++ 程序运行。不要把该目录当作当前第一方源码，也不要把 `.pyc` 文件加入发布包。

## 4. 主要功能模块

### 4.1 AppData 与 Translation

`AppData` 负责：

- 创建 `launch_config`、`custom_data` 和 `MOD_loader`。
- 读取 `global_settings.json` 和 `custom_configs.json`。
- 保存上次选择的配置、背景、窗口大小和 ReShade 默认开关。
- 在程序目录和 `_internal` 目录之间查找资源。

`Translation` 根据 Windows 用户 UI 语言选择翻译，当前 `translations.json` 提供 10 种语言。新增界面文本时，应同时补齐语言键和回退文本。

### 4.2 ConfigManager 与启动模式

启动配置支持四种模式：

| 模式 | 后缀 | 说明 |
|---|---|---|
| XXMI | `_xxmi` | 使用所选 XXMI 模块的 `d3d11.dll`，启动程序和注入目标由模块元数据决定 |
| Built-in | `_builtin` | 使用内置 Mod 加载器的 `d3d11.dll` |
| Game | `_reshade` | 直接启动游戏，可附加 ReShade64.dll |
| Custom | `_custom` | 按用户选择的 DLL 列表注入 |

`ConfigManager` 还负责：

- 根据 `version.json` 的 `xxmi_modules` 推导 XXMI 模块、启动程序和注入目标。
- 从 `version.json` 查找内置加载器元数据。
- 处理鸣潮启动器和客户端、终末地官方启动器和游戏进程之间的路径转换。
- 为选中的游戏创建桌面快捷方式。

### 4.3 ProcessManager 与 3dmloader

`ProcessManager` 的主要职责是：

1. 将 JSON 配置转换为注入计划。
2. 启动前准备 ReShade Preset。
3. 创建 Job Object。
4. 运行可选的预启动命令。
5. 创建挂起游戏进程。
6. 选择根 PID 或等待子进程 PID。
7. 调用 `3dmloader.dll` 执行 DIRECT/HOOK 注入。
8. 校验目标进程是否加载了对应模块。
9. 返回可监控、可终止的 `LaunchSession`。

DLL 注入顺序固定为：

```text
ReShade64.dll -> d3d11_path/内置加载器 -> dll_files 原顺序
```

所有 DLL 必须存在；缺失 DLL 不会静默跳过，而是直接阻止启动。

### 4.4 ReShade 与 ShaderPackManager

当前发布包预置 `focus.ini`、`focus2.ini` 和精简 `reshade_shaders` Shader/贴图文件；内置游戏补丁 Addon 也会随包提供。启动器提供：

- lite 切换：每次从当前 `ReShade/Presets` 下的所有 `.ini` 读取活动 `Techniques`，动态计算并部署当前需要的 Shader 和纹理依赖闭包。
- full 包：完整 Shader 和纹理集合。
- `full.json`：完整包总大小、总哈希和分片信息。
- `pack.json`：Shader ZIP 内每个文件的路径、大小和 SHA-256。

首次 ReShade 启动时，`ReShadePresetService` 会把根目录的 `.ini` 预设复制到 `ReShade/Presets/<游戏名>/`，并写入对应的 `PresetPath`。已有游戏预设目录不会被覆盖；Presets 根目录缺失时不会强制生成用户目录。安装器对默认预设和默认 `reshade_shaders` 使用“仅在文件不存在时安装”规则，避免升级覆盖用户修改。

Shader 切换使用：

- `ReShade/reshade_shaders.stage`
- `ReShade/reshade_shaders.rollback`
- `custom_data/shader_pack_state.json`
- `custom_data/shader_pack_manifest.json`

切换失败时优先恢复 rollback；启动时 `Recover()` 会尝试修复未完成事务。

### 4.5 Mod loader 与 Mod preset

内置加载器 ZIP 由 `tools/build_mod_loader_packs.py` 生成，ZIP 中不允许包含用户的 `Mods/` 或 `d3dx_user.ini`。安装时会先解压到 staging，完成路径安全检查并确认 `d3d11.dll` 后再复制到正式目录。

`ModPresetService` 用于把 `d3dx_user.ini` 中的参数同步到 Mod 目录下的 `.ini` 文件。它只处理 `[Constants]` 段中的 `$变量`，并生成日志。

### 4.6 XXMIScanner

XXMI 模式固定支持 GIMI、HIMI、SRMI、ZZMI、WWMI 和 EFMI。`version.json` 的 `xxmi_modules` 保存每个模块的启动 EXE、目标 EXE、相对路径、启动参数和进程超时；旧的 `xxmi_launch_args_*` 字段仍作为兼容回退。

| 模块 | 启动程序 | 注入目标 | 默认参数 |
|---|---|---|---|
| GIMI | `GenshinImpact.exe` 或 `YuanShen.exe` | 同启动程序 | 空 |
| HIMI | `BH3.exe` | 同启动程序 | 空 |
| SRMI | `StarRail.exe` | 同启动程序 | 空 |
| ZZMI | `ZenlessZoneZero.exe` 或 `ZenlessZoneZeroBeta.exe` | 同启动程序 | 空 |
| WWMI | `Wuthering Waves.exe` | `Client-Win64-Shipping.exe` | `-dx11`，自动追加 `-krqlv=<tier>` |
| EFMI | 官方 `Launcher.exe`，回退版本目录的 `Games.exe` | `Endfield.exe` | 启动器为空；直接启动 Endfield 时使用 `-force-d3d11` |

自动查找按以下来源收集候选：

- `XXMI Launcher Config.json` 的 `game_folder` 和 `launcher_folder`。
- Windows `MuiCache`、`AppSwitched`、`ShowJumpView` 注册表路径。
- HoyoPlay `gamedata.dat`、各游戏 `Player.log`/`output_log.txt`。
- Kuro Launcher `kr_starter_game.json`。
- 已知安装目录、Steam `libraryfolders.vdf`/`appmanifest` 和 Epic `LauncherInstalled.dat`。
- 以上来源未命中时，才进行驱动器深度扫描。

快速扫描有 300 ms、4096 个目录项和最大深度限制，适合 UI 线程；深度扫描在工作线程中运行并支持取消。扫描结果会按目标路径去重；多个安装会显示候选选择对话框，用户取消时不创建配置。新配置不会覆盖已有 `launch_config`，同名配置使用递增后缀。

### 4.7 UpdateClient 与 Updater

更新流程：

```text
检查 GitHub latest release
  -> 校验 tag、资产名、URL、大小和 SHA-256
  -> 下载到 .part
  -> SHA-256 校验
  -> 启动独立 Updater
  -> 等待主程序退出
  -> 备份程序文件
  -> Inno Setup 静默安装
  -> 校验 ProductVersion
  -> 重启程序
```

更新备份会跳过用户配置、Presets、reshade_shaders、Mods 和 `d3dx_user.ini`。安装失败时恢复备份；安装成功但重启失败时，更新器会保留安装结果并提示错误。

## 5. 数据与运行时目录

### 5.1 程序目录

正常运行版以 EXE 所在目录作为根目录。主要文件：

```text
ReShade Launcher Build.exe
ReShade Debug.exe
ReShadeLauncherUpdater.exe
3dmloader.dll
translations.json
version.json
ReShade/ReShade64.dll
ReShade/sound/camera.wav
shader-packs/
```

### 5.2 用户目录

```text
launch_config/*.json
custom_data/global_settings.json
custom_data/custom_configs.json
custom_data/shader_pack_state.json
custom_data/shader_pack_manifest.json
ReShade/reshade_config/*.ini
ReShade/Presets/<游戏名>/
ReShade/reshade_shaders/
MOD_loader/<加载器名>/Mods/
MOD_loader/<加载器名>/d3dx_user.ini
```

### 5.3 LocalAppData

```text
%LOCALAPPDATA%\ReShade-Launcher\logs\
%LOCALAPPDATA%\ReShade-Launcher\shader-packs\full.zip
%LOCALAPPDATA%\ReShade-Launcher\updates\
%LOCALAPPDATA%\ReShade-Launcher\updater\
%LOCALAPPDATA%\ReShade-Launcher\rollback\
```

## 6. 构建环境

### 6.1 必需软件

- Windows 10/11 x64。
- Visual Studio，安装 C++ x64 工具链。
- CMake 3.25 或更高。
- Ninja。
- Python 3。
- Inno Setup 6，仅在生成安装包时需要。
- 可用的 `3dmloader.dll`。

`tools/build_release.ps1` 会通过 `vswhere.exe` 查找 Visual Studio、CMake、Ninja、Inno Setup 和 Python。即使这些工具不在 `PATH` 中，只要位于 Visual Studio 或常见安装目录，也可能自动找到。

### 6.2 配置 CMake

推荐直接使用项目的 CMake Presets：

```powershell
cd D:\DEV\ReShade-Launcher

cmake --preset windows-x64-release
cmake --build --preset windows-x64-release --clean-first
ctest --preset windows-x64-release --output-on-failure
```

Debug 构建：

```powershell
cmake --preset windows-x64-debug
cmake --build --preset windows-x64-debug
ctest --preset windows-x64-debug --output-on-failure
```

生成目录：

```text
build\release\bin\
build\debug\bin\
```

### 6.3 原生 3dmloader

启动器运行需要 `3dmloader.dll`。该 DLL 由 `native/3dmloader/InjectorLib.vcxproj` 构建，源码和 GPLv3 许可见：

```text
native\3dmloader\
```

在 Visual Studio 的 x64 开发者命令行中可执行：

```powershell
& '<Visual Studio 安装目录>\MSBuild\Current\Bin\MSBuild.exe' `
  .\native\3dmloader\InjectorLib.vcxproj `
  /p:Configuration=Release /p:Platform=x64 /m
```

将生成的 `x64\Release\3dmloader.dll` 复制到仓库根目录，再执行主程序构建或打包。`build_release.ps1` 不会替用户编译这个原生 DLL，但会在打包时复制根目录的 `3dmloader.dll`。

### 6.4 一键构建发布包

最简单的方式是使用发布脚本：

```powershell
cd D:\DEV\ReShade-Launcher
powershell -NoProfile -ExecutionPolicy Bypass -File .\tools\build_release.ps1
```

该脚本默认执行：

1. CMake 配置。
2. Clean Build。
3. CTest。
4. 生成 Mod loader 下载包。
5. 更新 `version.json`。
6. 生成旧版更新清单。
7. 构建 lite/full Shader 包。
8. 生成完整 Shader 分片和描述文件。
9. 组装 `dist\ReShade Launcher`。
10. 生成 Inno Setup 安装器。
11. 生成便携版 ZIP。
12. 校验包内是否误带用户数据或默认 Shader 内容。

日常开发可以显式使用增量构建：

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\tools\build_release.ps1 -Incremental
```

Debug 版：

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\tools\build_release.ps1 -Configuration Debug
```

注意：发布脚本会重建 `dist\release`、`dist\portable` 和 `dist\ReShade Launcher`，不要把唯一一份发布产物放在这些生成目录中。

## 7. 测试

### 7.1 Python 打包工具测试

```powershell
python -m pytest tests -q
```

如果只验证 Shader pack 构建器：

```powershell
python -m pytest tests\test_shader_pack_builder.py -q
```

### 7.2 C++ 核心测试

在完成 CMake 配置后：

```powershell
ctest --preset windows-x64-release --output-on-failure
```

也可以直接运行：

```powershell
.\build\release\bin\ReShadeLauncherCoreTests.exe
```

C++ 测试主要覆盖：

- 配置保存和解析。
- 内置加载器元数据。
- DLL 注入计划顺序。
- ReShade Preset 准备。
- Mod preset 同步。
- Shader pack 切换和恢复。
- SHA-256。
- 进程树和 Job Object 清理。

### 7.3 原生注入测试资源

`tests/native/` 提供测试目标 EXE 和探针 DLL：

```powershell
powershell -ExecutionPolicy Bypass -File .\tests\native\build_test_binaries.ps1
```

当前构建脚本不会自动把原生注入测试接入 CTest；进行注入改动时，应显式构建测试二进制并执行对应的真实注入测试。

## 8. 资源生成

正常情况下这些步骤由 `tools/build_release.ps1` 自动调用，手工执行仅适合调试。

### 8.1 生成 Mod loader 下载包

```powershell
python .\tools\build_mod_loader_packs.py `
  --mod-loader-root .\MOD_loader `
  --output-dir .\mod-loaders `
  --version-file .\version.json
```

脚本会：

- 排除 `Mods/` 和 `d3dx_user.ini`。
- 要求每个加载器包含 `d3d11.dll`。
- 生成确定性的 `.zip`。
- 把大小和 SHA-256 写回 `version.json`。

### 8.2 生成 Lite/Full Shader 包

```powershell
python .\tools\build_shader_packs.py `
  --source .\ReShade `
  --out-dir .\build\release\shader-packs `
  --preset focus.ini `
  --preset focus2.ini
```

发布包内置的 `lite.zip` 仅作为干净安装的初始默认内容；运行时从完整模式切换到精简模式时不会解压这个固定 ZIP，而是重新扫描当前所有预设并生成动态精简目录。

输出：

```text
build\release\shader-packs\lite.zip
build\release\shader-packs\full.zip
```

构建发布包内的初始 `lite.zip` 时只扫描显式指定的预设，并只按其中活动的 `Techniques` 收集 Effect、Include 和纹理依赖；运行时的精简切换会改为扫描当前 `ReShade/Presets` 下全部预设。`TechniqueSorting` 和仅保存参数的 `[Effect.fx]` 段不计入依赖。Full 包包含源目录中的全部 Shader 和纹理。

### 8.3 生成完整 Shader 分片

```powershell
python .\tools\build_full_shader_source.py `
  --full-zip .\build\release\shader-packs\full.zip `
  --output-dir .\shader-packs
```

输出：

```text
shader-packs\full-<hash前缀>.part01
shader-packs\full-<hash前缀>.part02
shader-packs\full.json
```

`full.json` 是运行时下载描述文件，包含总大小、总哈希和每个分片的哈希。

### 8.4 生成旧版更新清单

```powershell
python .\tools\generate_update_manifest.py `
  --source . `
  --out .\update_manifest.json
```

该清单用于兼容旧版启动器，不是当前 C++ 更新器的主要更新协议。

## 9. 打包

### 9.1 一键发布打包

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\tools\build_release.ps1
```

预期产物：

```text
dist\release\ReShade-Launcher-installer-v3.1.2.exe
dist\release\ReShade-Launcher-portable-v3.1.2.zip
```

`dist\release` 只应包含安装器和便携包，不应包含完整 Shader 源、用户配置或 Mods。

### 9.2 手工运行 Inno Setup

发布脚本组装好 `dist\ReShade Launcher` 后，可以手工运行：

```powershell
& 'C:\Program Files (x86)\Inno Setup 6\ISCC.exe' `
  "/DMyAppVersion=3.1.2" `
  .\packaging\ReShade-Launcher.iss
```

安装器脚本会：

- 安装三个 EXE。
- 安装 `3dmloader.dll`、翻译、版本和资源。
- 创建开始菜单和桌面快捷方式。
- 保留已有的用户配置、Presets、Mods 和 `d3dx_user.ini`。
- 删除旧 Python `_internal` 和旧 Shader 副本。

### 9.3 发布前校验

使用已构建的 Release 目录和完整 Shader 描述文件：

```powershell
python .\tools\verify_online_release.py `
  --tag v3.1.2 `
  --release-dir .\dist\release `
  --payload-version .\version.json `
  --full-descriptor .\shader-packs\full.json `
  --manifest-url https://raw.githubusercontent.com/v4806/ReShade-Launcher/main/update_manifest.json
```

该脚本还会验证：

- Release 是否已经发布，且资产名只有安装器和便携包。
- Release 资产大小和 SHA-256。
- 最新 Release tag。
- 6 个 Mod loader ZIP。
- 完整 Shader 包分片和拼接结果。
- 旧版更新清单格式。


### 9.4 本机安装（不发布）

完成打包后，可以只替换本机安装，不访问 GitHub、不上传任何 Release：

```powershell
& '.\dist\release\ReShade-Launcher-installer-v3.1.2.exe' `
  /VERYSILENT /SUPPRESSMSGBOXES /NORESTART `
  /DIR="D:\ReShade Launcher"
```

安装前确认启动器和游戏没有运行。安装器的 `UsePreviousAppDir` 会保留已有路径，显式 `/DIR` 用于确保本机安装到当前使用的目录。安装后检查 `D:\ReShade Launcher\version.json`、`launch_config` 和 `custom_data`；不要删除或覆盖用户的 Presets、Mods、`d3dx_user.ini`。

### 9.5 发布 GitHub Release

准备好安装器、便携包和 Release Notes 后，可执行：

```powershell
.\tools\publish_release.ps1 `
  -Tag v3.1.2 `
  -NotesFile .\docs\releases\v3.1.2.md
```

脚本会读取 `GH_TOKEN`、`GITHUB_TOKEN` 或 Git 凭据，创建/复用 draft Release，上传资产，校验大小和 digest，再发布。

不要把 GitHub Token 写进仓库、脚本参数或发布说明。

## 10. 修改代码时的约定

1. 修改 C++ 头文件后优先执行一次 clean build，避免旧对象文件混入。
2. 修改配置字段时，同时更新：
   - 配置编辑器。
   - `ConfigManager` 默认创建逻辑。
   - 启动注入计划。
   - 相关测试。
3. 修改界面文本时，同步更新 `translations.json` 中所有语言的键。
4. 修改 Mod loader 或 Shader 源资源后，重新生成 ZIP、清单和 `version.json`。
5. 不要在仓库中提交：
   - `launch_config/`
   - `custom_data/`
   - `MOD_loader/**/Mods/`
   - `MOD_loader/**/d3dx_user.ini`
   - 日志文件
   - 用户的 Presets 或 Shader 修改。
6. 更新器、安装器和启动器必须保持同一版本和同一资产命名规则。
7. `3dmloader.dll` 是 GPLv3 组件，源码、构建说明和许可证必须随项目保留。

## 11. 常见问题

### CMake 或 Ninja 找不到

确认 Visual Studio 安装了 C++ x64 工具链，并从 Visual Studio Developer PowerShell 运行构建命令，或直接使用 `tools/build_release.ps1` 自动搜索环境。

### 主程序能编译，但运行时找不到 3dmloader.dll

确认仓库根目录存在 `3dmloader.dll`，并在打包前再次执行原生构建。构建目录中的 DLL 会被复制到 EXE 同目录；便携包还会额外放入 `_internal/3dmloader.dll`。

### 启动时提示权限或 UAC

这是预期行为。程序 Manifest 要求管理员权限，目的是支持安装、更新、注入和写入受保护目录。

### 更新检查失败

检查：

- 当前 EXE 是否有有效的 ProductVersion。
- GitHub latest release 是否存在精确命名的安装包。
- Release 资产是否有 SHA-256 digest。
- 网络代理是否能访问 `api.github.com` 和 GitHub 下载地址。

### Shader 包切换失败

检查 `pack.json`、manifest、`shader_pack_state.json` 和 rollback/staging 目录。程序启动时会尝试自动恢复；如果 manifest 缺失，通常需要重新切换一次完整包。

### 发布校验失败

优先确认：

- `dist\release` 文件名和版本号。
- `version.json` 中的 Mod loader 大小和哈希。
- `shader-packs/full.json` 的分片大小和哈希。
- 旧版 `update_manifest.json` 的项目数量是否与校验脚本一致。

## 12. 推荐开发流程

一般修改可以按以下顺序进行：

```text
修改源码或资源
  -> 增量 CMake 构建
  -> 运行相关 Python/C++ 测试
  -> 启动 Debug 版验证
  -> 生成完整 Release 构建
  -> 执行发布前校验
  -> 创建 draft Release 并检查资产
  -> 发布正式 Release
```

对于只改界面或配置逻辑的改动，可以先用 Debug 版快速验证；对于影响注入、安装器、更新器、Shader 事务或发布资产的改动，最终必须使用完整 Release 构建和打包流程验证。