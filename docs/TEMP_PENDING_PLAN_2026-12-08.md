# ReShade Launcher 未落实计划（临时）

- 生成日期：2026-12-08
- 源码目录：`D:\DEV\ReShade-Launcher`
- 当前本地安装目录：`D:\ReShade Launcher`
- 用途：记录本轮会话中尚未落实的需求，供后续直接实施和验收
- 说明：本文件只列出未完成事项；已经完成并有工作区或安装目录证据的内容放在“当前基线”中，不重复计划

## 一、当前基线（不重做）

以下内容已经存在于当前工作区或本地安装目录：

1. 已用用户提供的 `ReShade64.dll` 替换仓库和本地安装中的 ReShade。
2. 已加入 `游戏补丁.addon64`，并删除 `REST.addon64`、`REST_Endfield.ini`、`REST_ZenlessZoneZero.ini`。
3. 已完成 XXMI 六模块元数据、启动程序与注入目标分离、WWMI/EFMI 特殊解析、候选扫描和候选选择等基础能力。
4. 已生成 `docs/DEVELOPMENT.md`，其中包含开发思路、功能模块、构建、测试和打包说明。
5. 当前本地安装为 v3.0.0，工作区已有对应的 Release 构建和安装器产物。

注意：当前工作区包含多项未提交修改，后续实施时必须保留这些改动，不得覆盖或回退无关内容。

## 二、三个模式共用的游戏预设选择

### 2.1 目标

在内置模式、游戏模式、自定义模式中，都先让用户选择游戏预设，再进入目标 EXE 解析或手动选择流程。

### 2.2 预设列表

固定显示以下入口：

1. 原神国服
   - 优先 `YuanShen.exe`
   - 共用 GIMI 模块
2. 原神国际服
   - 优先 `GenshinImpact.exe`
   - 共用 GIMI 模块
3. 崩坏3
   - `BH3.exe`
   - HIMI
4. 崩坏：星穹铁道
   - `StarRail.exe`
   - SRMI
5. 绝区零
   - `ZenlessZoneZero.exe` 或 `ZenlessZoneZeroBeta.exe`
   - ZZMI
6. 鸣潮
   - 启动程序：`Wuthering Waves.exe`
   - 注入目标：`Client-Win64-Shipping.exe`
   - WWMI
7. 明日方舟：终末地
   - 优先官方 `Launcher.exe` / `Games.exe`
   - 注入目标：`Endfield.exe`
   - EFMI
8. 蓝色星原
   - `AzurPromilia.exe`
   - 独立预设，不新增到现有六模块 XXMI 列表
9. 自定义
   - 不进行预设校验
   - 直接进入手动目标 EXE 选择

### 2.3 选择流程

1. 用户点击某个模式的“添加游戏”。
2. 弹出统一游戏预设列表。
3. 选择预设游戏后，后台自动检索安装目录。
4. 无论检索到多少个安装，结果确认界面都必须提供“手动更改”入口；自动检测成功不直接锁定结果。
5. 检索到 1 个安装：显示完整路径，提供“使用检测结果”和“手动更改”。
6. 检索到多个安装：弹出候选选择列表，显示启动程序、注入目标、安装路径和来源，同时提供“手动更改”。
7. 没有检索到安装：直接进入手动选择 EXE。
8. 手动选择的预设 EXE 必须属于所选预设；不匹配时拒绝并允许重新选择或取消。
9. 选择“自定义”时跳过预设扫描，直接手动选择任意目标 EXE。
10. 手动选择是自动检索结果的最终覆盖权，不要求先清除自动结果；取消时不创建或修改配置。

### 2.4 自动检索与解析

- 六个 XXMI 游戏复用现有 `XXMIScanner`、`XXMIModuleDefinition` 和 `ResolveXXMIPrograms`。
- 原神国服、国际服共用 GIMI 扫描结果，但分别按 `YuanShen.exe`、`GenshinImpact.exe` 过滤。
- 鸣潮必须继续区分包装器和实际注入目标。
- 终末地必须继续优先解析官方启动器，再定位 `Endfield.exe`。
- 同一注入目标路径只保留一个候选。
- 候选优先级保持：已有配置/日志/注册表/平台记录、已知路径、深度扫描。
- 蓝色星原采用独立扫描规则：已有配置、Windows 使用记录、安装目录、已知路径和深度扫描。

### 2.5 蓝色星原启动模板

以现有 `launch_config/AzurPromilia_custom.json` 和用户提供的快捷方式为参考，新配置只继承：

- `launch_program`
- `target_program`
- `launch_args`
- 默认参数：`-start=azurpromilia_launcher`

不得继承参考配置中的：

- `dll_files`
- `reshade_dll`
- `force_center_window`
- `center_window_duration`
- DPI 或其他 UI 设置

### 2.6 三个模式的 DLL 决策

- 内置模式：使用目标游戏对应的内置 Mod 加载器。
- 游戏模式：根据现有 ReShade 开关，只决定是否注入 `ReShade64.dll`。
- 自定义模式：目标 EXE 确定后，进入自定义 DLL 列表流程。

内置模式仍显示全部预设。对于没有内置加载器的游戏，沿用现有流程：创建配置、提示缺少加载器、打开加载器目录供用户手动放置。

### 2.7 配置兼容

- 不迁移、不改写已有 `launch_config/*.json`。
- 新配置遇到同名文件时必须使用递增后缀，不得覆盖旧配置。
- 预设解析得到的 `launch_program`、`target_program`、`launch_args` 必须写入新配置，不能继续对所有游戏统一套用 `-force-d3d11`。

## 三、自定义模式多 DLL 列表

### 3.1 目标

恢复旧 Python 版本的自定义 DLL 列表弹窗，不再只弹出一次只能单选的资源管理器窗口。

### 3.2 正确流程

`选择游戏预设/自定义 -> 确认目标 EXE -> 弹出 DLL 列表 -> 创建配置`

### 3.3 列表弹窗能力

- 列表显示已添加 DLL 的完整路径。
- “添加”按钮每次打开支持多选的 DLL 文件选择框，可反复添加。
- 支持删除当前选中项。
- 支持清空全部。
- 支持上移、下移调整注入顺序。
- “下一步”确认列表。
- “取消”结束流程，不创建配置。
- 列表为空时提示并取消创建。
- 相同路径按大小写不敏感去重。
- 添加前验证文件存在。
- `ReShade64.dll` 继续遵守现有规则：由独立 ReShade 开关控制，不重复写入 `dll_files`。

### 3.4 兼容

- 不改变自定义模式现有配置字段。
- 不改变注入器、`3dmloader.dll` 或 `injection_method` 行为。

## 四、XXMI 模式的 `XXMI Launcher.exe` 自动检索

### 4.1 目标

点击 XXMI 模式时，先自动查找 `XXMI Launcher.exe`，而不是立即弹出文件选择器。

### 4.2 检索来源与顺序

1. 已有 XXMI 配置中的 `xxmi_launcher_path`
2. Windows `MuiCache`、`AppSwitched`、`ShowJumpView`
3. 桌面、开始菜单及安装目录中的 XXMI 快捷方式
4. 已知目录，例如 `XXMI\Resources\Bin`
5. 以上均失败后执行深度扫描

扫描必须在后台线程执行，不得阻塞主界面。

### 4.3 结果确认与手动兜底

无论自动扫描成功还是失败，都必须保留手动选择入口；自动检测成功不直接锁定结果，手动选择是自动结果的最终覆盖权。

- 找到 1 个：显示完整路径，提供“使用此文件”和“手动更改”。
- 找到多个：列出全部候选，提供一个候选选择入口和“手动更改”。
- 找到 0 个：直接进入手动选择文件流程。

手动选择必须验证：

- 文件名是 `XXMI Launcher.exe`。
- 文件存在。
- 能向上解析出有效 XXMI 根目录，至少存在 `Resources`、模块目录或 `XXMI Launcher Config.json`。

验证失败时显示本地化提示，并允许重新选择或取消。取消后不创建配置、不修改已有配置。

## 五、界面多语言补全

### 5.1 已确认问题

中文环境仍会显示英文，至少包括：

- `Waiting for target process...`
- `Target process did not start in time`

截图只是示例，必须做完整审计，不能只替换这两条。

### 5.2 审计范围

检查所有用户可见文本：

- `SetStatus(...)`
- `ShowInfo(...)`
- `ShowError(...)`
- `ShowDetails(...)`
- 配置创建和编辑弹窗
- 模式选择、游戏候选、DLL 列表
- 下载、更新、Shader 切换、Mod 预设
- 注入进度和启动失败信息
- 候选来源标签，例如 `deep scan`

纯调试日志、文件路径、命令参数和内部技术标识不需要翻译。

### 5.3 实施方式

- UI 层不得直接显示核心层抛出的英文状态或错误。
- 为 `ProcessManager::WaitForTargetPid` 等运行时消息增加稳定映射。
- 已知错误映射为本地化模板，保留动态路径或文件名。
- 无法识别的技术错误显示本地化通用说明，原始英文只写入调试日志。
- 新增翻译键至少包括：
  - `cxx.launch.status.waiting_target_process`
  - `cxx.launch.error.target_timeout`
  - `cxx.launch.error.multiple_target_processes`
  - `cxx.launch.error.previous_process_running`
  - `cxx.launch.error.unexpected`
- 新键需要补齐 `translations.json` 中现有的所有语言表，至少不能出现中文环境回退到英文。

### 5.4 验收

- 中文系统下，正常状态、成功提示、失败提示、候选弹窗和 DLL 弹窗不再出现未翻译的功能性英文。
- 英文技术详情只允许出现在调试日志中。
- 切换其他已有语言时，新增键不因缺失而回退到无关语言。

## 六、测试、构建与本地安装

### 6.1 自动化测试

至少覆盖：

- 原神国服/国际服入口分别解析正确 EXE。
- HIMI、SRMI、ZZMI、WWMI、EFMI 预设解析正确。
- 鸣潮包装器与实际注入目标解析正确。
- 终末地官方启动器和直接启动回退正确。
- 蓝色星原启动字段正确，DLL/窗口/DPI 字段不继承。
- 游戏预设检索到单候选、多候选或无候选时，均能进入手动兜底。
- 游戏预设成功结果页存在“手动更改”，失败流程直接进入手动选择。
- 自定义 DLL 去重、顺序调整、空列表和取消。
- `XXMI Launcher.exe` 单候选、多候选、无候选和手动兜底。
- `XXMI Launcher.exe` 成功结果页存在“手动更改”，失败流程直接进入手动选择。
- 手动选择错误文件时拒绝并允许重选，取消后无副作用。
- 已有配置不被覆盖，新配置使用递增后缀。
- 所有新增翻译键在现有语言表中存在。
- 启动等待和超时错误在中文环境中返回中文。

### 6.2 构建与测试命令

```powershell
cmake --preset windows-x64-release
cmake --build --preset windows-x64-release
ctest --preset windows-x64-release --output-on-failure
```

### 6.3 打包

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\tools\build_release.ps1
```

### 6.4 本地安装

```powershell
& '.\dist\release\ReShade-Launcher-installer-v3.0.0.exe' `
  /VERYSILENT /SUPPRESSMSGBOXES /NORESTART `
  /DIR="D:\ReShade Launcher"
```

安装前后必须确认：

- 启动器和游戏没有运行。
- 已有 `launch_config` 不被迁移或覆盖。
- 已有 `custom_data`、`Presets`、`Mods`、`d3dx_user.ini` 不被删除。
- 安装后版本和新增功能可在本地直接使用。

## 七、明确不做

- 不发布到 GitHub Release 或其他线上平台。
- 不自动输入、控制、截图或操控游戏窗口。
- 不修改现有 XXMI 的 `direct` 注入方式和 `3dmloader.dll` 流程。
- 不自动迁移或重写用户已有启动配置。
- 不新增 APMI、JASM 等未在本轮要求中的预设入口。

## 八、建议实施顺序

1. 建立三个模式共用的游戏预设元数据和解析结果。
2. 实现游戏预设选择、自动检索和手动兜底界面。
3. 实现自定义模式多 DLL 列表弹窗。
4. 实现 XXMI 模式 `XXMI Launcher.exe` 自动检索和手动兜底。
5. 完成界面文本与运行时错误的多语言映射。
6. 补充测试，执行 Release 构建、打包和本地安装验证。

## 九、逐项实施与编译测试纪律

本次实施必须按以下顺序逐项进行。每完成一项，都必须立即执行一次配置、编译和测试，确认结果后再进入下一项，禁止把所有改动一次性完成后才统一验证。

### 9.1 每项固定检查

每项完成后执行：

```powershell
cmake --preset windows-x64-release
cmake --build --preset windows-x64-release
ctest --preset windows-x64-release --output-on-failure
```

若某项只修改计划文档或翻译资源，也必须至少执行对应构建与现有测试，防止资源键、JSON 或打包输入被破坏。检查失败时，先修复并重跑，不进入下一项。

### 9.2 逐项验收清单

- [x] 1. 建立游戏预设元数据、目标解析结果和蓝色星原启动模板。
  - 测试：六个 XXMI 游戏、原神国服/国际服、蓝色星原字段继承规则。
- [x] 2. 实现三个模式的游戏预设选择、自动检索、始终可手动兜底和候选确认。
  - 测试：单候选、多候选、无候选均存在手动入口；取消无副作用；错误 EXE 被拒绝。
- [x] 3. 实现自定义模式多 DLL 列表弹窗。
  - 测试：多选添加、重复去重、删除、清空、上移、下移、空列表和取消。
- [x] 4. 实现 XXMI 模式 `XXMI Launcher.exe` 自动检索与始终可手动兜底。
  - 测试：单候选、多候选、无候选、错误文件、取消。
- [x] 5. 完成界面文本和运行时错误的多语言补全。
  - 测试：翻译键覆盖、中文启动等待和超时消息、候选来源标签。
- [x] 6. 执行完整 Release 构建、测试、打包和本地安装验证。
  - 测试：最终全量 `ctest`、安装后启动器可运行、已有配置和用户数据不被覆盖。

### 9.3 回归保护

- 每项修改前检查现有相关行为，修改后只验证受影响行为和必需回归。
- 不修改与当前项无关的普通 ReShade、XXMI、内置加载器、自定义模式配置行为。
- 不覆盖 `launch_config`、`custom_data`、`Presets`、`Mods`、`d3dx_user.ini`。
- 每项完成后在本计划书中把对应复选框改为 `[x]`，并把实际执行的测试结果记录在本节末尾。

### 9.4 执行记录

- 2026-12-08：已补充逐项编译测试方案，并完成后续逐项实施记录。
- 2026-12-08：第 1 项完成；cmake --build --preset windows-x64-release 与 ctest --preset windows-x64-release --output-on-failure 通过（1/1）。

- 2026-12-08：第 2 项完成；预设解析、创建配置和手动兜底代码已编译，ctest 通过（1/1）。

- 2026-12-08：第 3 项完成；DLL 列表弹窗已编译，现有自定义 DLL 去重/顺序测试通过（ctest 1/1）。

- 2026-12-08：第 4 项完成；XXMI 启动器候选/根目录校验已编译，ctest 通过（1/1）。

- 2026-12-08：第 5 项完成；启动等待/超时错误及新增界面键已加入 10 个语言，翻译键覆盖检查、ctest 均通过。

- 2026-12-08：第 6 项完成；完整 build_release.ps1 通过，安装器退出码 0；安装后版本/翻译/预设资源校验通过，原 launch_config 文件保留。
