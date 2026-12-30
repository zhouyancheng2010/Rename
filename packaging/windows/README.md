# Windows 打包（MSI / NSIS / 单文件便携 / ZIP 便携）

## 构建

前置：已运行 `Build All`（C++ Local Hub、`rh-service.exe`、`RenameHubShellExt.dll`、前端、Electron 运行时均已就绪），本机有 NSIS 3.x 与 WiX 5。

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\build-windows-packages.ps1
```

产物在 `artifacts/win/`：

| 文件 | 形态 | 说明 |
|---|---|---|
| `RenameHub-<版本>-setup.exe` | NSIS 安装包 | 每机器安装到 `%ProgramFiles%\RenameHub`；注册服务、经典右键、开始菜单/桌面快捷方式与卸载项 |
| `RenameHub-<版本>-portable.exe` | 单文件便携 | 首次运行解压到 `%LOCALAPPDATA%\RenameHub\Portable\<版本>-<构建>` 并启动；支持 `/EXTRACT` 仅解压；不默认注册服务/右键 |
| `RenameHub-<版本>.msi` | MSI | WiX 5 构建，每机器安装；安装/卸载由 Windows Installer 管理；静默安装需管理员终端 |
| `RenameHub-<版本>-win-x64-portable.zip` | ZIP 便携 | 解压后直接运行 `RenameHub.exe`；不默认注册服务/右键 |
| `SHA256SUMS.txt` | 校验和 | 四个产物的 SHA256 |

## 应用内容

- Electron 桌面壳（`RenameHub.exe`，已用 rcedit 写入图标与版本信息）
- `resources/app/`：桌面壳源码与图标
- `resources/hub/rh-hub.exe`：C++20 本机执行引擎
- `resources/hub/web/`：Vue 3 工作台静态资源
- `rh-service.exe`：`RenameHubAgent` Windows 服务（延迟自动启动、失败重启、进程守护）
- `RenameHubShellExt.dll`：经典资源管理器右键组件（`IExplorerCommand`）
- `scripts/renamehub-service.ps1`：便携版/修复用的服务与右键注册脚本
- `README.txt`：安装与便携说明

## 安装包注册与清理行为

### NSIS（setup.exe）

- 每机器安装（`RequestExecutionLevel admin`，默认 `D:\Program Files\RenameHub`；若 D: 不存在回退 `%ProgramFiles%\RenameHub`），安装/卸载均会触发 UAC。
- 安装流程：停止并删除旧的 `RenameHubAgent` 服务 → 清理旧右键注册（HKLM/HKCU）→ 结束安装目录下的 `RenameHub.exe` / `rh-hub.exe` 进程 → 复制文件 → 写入 `AppPath` → 执行 `rh-service.exe install --hub "<安装目录>\resources\hub\rh-hub.exe" --web-root "<安装目录>\resources\hub\web"` → 创建快捷方式与卸载项。
- 服务注册失败时（退出码非 0）回滚已复制的文件、注册表与右键项，并以非 0 退出码结束；静默安装不会静默成功。
- 经典右键默认注册（HKLM，per-machine，见下方“资源管理器右键”）；安装时会先清理 HKLM/HKCU 旧注册再写入新注册，卸载时清理，避免旧版本残留导致 Explorer 加载问题。
- 卸载流程：`rh-service.exe uninstall`（失败时回退 `sc stop/delete`）→ 结束安装目录下的进程 → 删除 HKLM/HKCU 右键项 → 删除快捷方式、卸载项、`AppPath`、`Software\RenameHubAgent` → 删除安装目录。
- 卸载默认保留用户数据：`%APPDATA%\RenameHub`、`%LOCALAPPDATA%\RenameHub\data`、`C:\ProgramData\RenameHub\service`（服务日志）。
- 经典右键当前写入 4 处：`*\shell`、`Directory\shell`、`Directory\Background\shell`（文件夹背景）、`Drive\shell`，均带 `MultiSelectModel=Player`；并随包安装 `RenameHubShellExt.ico` 供菜单图标使用。Windows 11 默认把经典条目放在“显示更多选项”。

### MSI（RenameHub-<版本>.msi）

- `Scope="perMachine"`，默认安装到 `D:\Program Files\RenameHub`（可用 `INSTALLFOLDER="<路径>"` 覆盖）；静默安装/卸载（`msiexec /qn`）需在管理员终端执行。
- 文件通过 `<Files Include="$(var.StageDir)\**" />` 收集；`rh-service.exe` 从 `build\msi-service\` 单独作为 `ServiceComponent` 的 KeyPath 安装，供 `ServiceInstall` 使用（构建脚本在生成 MSI 前把 `rh-service.exe` 移出 MSI stage，避免重复文件）。
- 服务：`ServiceInstall`（`RenameHubAgent`、LocalSystem、自动启动、`run` 参数）+ `ServiceControl`（安装时启动、安装/卸载时停止并删除）；`Registry` 表写入 `HKLM\Software\RenameHubAgent` 的 `HubExe` / `WebRoot`；`ConfigureService` 自定义动作在 `InstallServices` 之后调用 `sc.exe config ... start= delayed-auto` 与 `sc.exe failure ...`，与 `rh-service.exe install` 的延迟自启和失败重启保持一致。
- 右键：`ContextMenuRegistration` 写入 HKLM 的 CLSID 与 `*\shell` / `Directory\shell` / `Drive\shell`（与 DLL `DllRegisterServer` 相同布局）；`CleanContextMenu`/`CleanContextMenuUser` 在 `WriteRegistryValues` 之前清理旧 HKLM/HKCU 注册；`AppRegistration` 写入 `HKLM/HKCU\Software\RenameHub` 的 `InstallDir` / `AppPath`，并在卸载时清理旧右键注册。
- 升级/覆盖/修复：`ServiceControl` 在 `InstallFiles` 之前停止并删除旧服务；`StopProcesses` 自定义动作在 `RemoveFiles` 之前（安装、修复、升级、卸载均适用）调用 `scripts\renamehub-service.ps1 -Action StopProcesses` 结束安装目录下的 `RenameHub.exe` / `rh-hub.exe`；`RemoveRegistryKey` 在卸载时清理服务配置、`AppPath`、右键项与快捷方式键。
- 卸载保留用户数据，与 NSIS 一致。

### 资源管理器右键（经典菜单，默认注册）

0.1.0 首版右键组件曾导致 Windows 11 25H2 的 Explorer 崩溃。根因已定位为 COM 引用计数缺陷：`ShellExt`/`ClassFactory` 共用一个全局计数，`Release` 归零删除对象时析构函数又自减一次，计数变为负数；下一次加载时 `DllGetClassObject` 返回已释放的工厂指针，Explorer 访问后崩溃（`shcore.dll` / StackHash）。修复后每个对象使用独立引用计数，模块计数单独维护；`rh_shell_ext_test.exe --lifecycle` 旧 DLL 在首轮即失败（`DllCanUnloadNow=0x1`），新 DLL 通过 4 轮加载/卸载、每轮 32 次对象生命周期测试。

当前安装包**默认注册**经典右键菜单（HKLM，per-machine）；修复后的 DLL 已在 Windows 11 25H2 上验证可被 Explorer 加载、枚举出“使用 RenameHub 重命名”，并通过 `FolderItem.InvokeVerb` 正确转发所选路径，无 Explorer 崩溃。如需临时关闭或清理：

```powershell
# 关闭并清理（管理员；同时清理 HKLM 与 HKCU）
powershell -NoProfile -ExecutionPolicy Bypass -File "<安装目录>\scripts\renamehub-service.ps1" -Action UnregisterContextMenu -Scope Machine

# 重新启用机器级右键（管理员）
powershell -NoProfile -ExecutionPolicy Bypass -File "<安装目录>\scripts\renamehub-service.ps1" -Action RegisterContextMenu -Scope Machine
```

注意：Windows 11 默认的简化右键菜单可能把经典条目放入“显示更多选项”；卸载安装包也会清理 HKLM/HKCU 两处注册。

### Windows 11 现代（一级）右键菜单（可选）

`packaging/windows/msix/` 提供稀疏 MSIX 包方案（复用现有 `RenameHubShellExt.dll` 与 CLSID，声明文件/文件夹/背景/驱动器现代菜单），配套脚本 `scripts/shell-modern-build.ps1`、`shell-modern-register.ps1`、`shell-modern-verify.ps1`；详见 `MODERN-MENU.md`。当前安装包**默认不自动注册现代菜单**（需要受信任代码签名证书；自签名测试证书只用于验证且不随包发布）。实测：现代菜单端到端 8 PASS/0 FAIL、经典菜单 8 PASS/0 FAIL、Explorer 无崩溃；现代菜单冷启动首次 7–15s（Explorer/AppX 激活开销）。

### 便携版

便携版（单文件 `/EXTRACT` 或 ZIP 解压目录）默认不写系统目录、不注册服务与右键。需要时在解压目录运行：

```powershell
# 注册服务 + 机器级右键（需要管理员权限）
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\renamehub-service.ps1 -Action RegisterAll

# 仅注册当前用户右键（无需管理员）
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\renamehub-service.ps1 -Action RegisterContextMenu -Scope User

# 查看服务、右键、AppPath 与路径有效性
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\renamehub-service.ps1 -Action Status

# 卸载服务 + 机器级右键（需要管理员权限）
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\renamehub-service.ps1 -Action UnregisterAll
```

- 便携目录移动后，服务中保存的 `HubExe` / `WebRoot` 会失效；`Status` 会提示 `MISSING`，应先 `UnregisterAll`，移动后再 `RegisterAll`。
- 脚本为非管理员场景给出明确错误并以退出码 5 结束，不会静默失败。

## MSI 说明

在本构建机上，Windows Installer 直接写入 `d3dcompiler_47.dll` 与 `vulkan-1.dll` 会返回错误 1310（系统拒绝写入），因此 MSI 包将这两个 Electron 运行时 DLL 放入 `optional-dlls/*.payload`，不放在根目录。实测 Electron 应用在缺少这两个 DLL 时仍可正常启动并完成全部功能；如某台机器需要它们，可将 `optional-dlls` 中的文件去掉 `.payload` 后缀后复制到安装根目录。

`rh-service.exe` 不放在 MSI stage 根目录，而是由构建脚本移到 `build\msi-service\` 后通过 `ServiceDir` 传给 WiX；`RenameHubShellExt.dll` 仍在 stage 中随 `<Files>` 安装。

## 已完成的验证

- `stage-windows-app.ps1` 已运行：stage 包含 `RenameHub.exe`、`resources/app`、`resources/hub/rh-hub.exe`、`resources/hub/web`、`rh-service.exe`、`RenameHubShellExt.dll`、`scripts/renamehub-service.ps1`、`README.txt`，并通过布局断言。
- `installer.nsi` 已用 NSIS 3.13 + `/INPUTCHARSET UTF8` 编译通过（最小 stage 语法验证）。
- `renamehub.wxs` 已用 WiX 5.0.2 编译通过（最小 stage 语法验证）；检查生成的 MSI 表：`ALLUSERS=1`、`ServiceInstall`/`ServiceControl`（Event 171）、`StopProcesses` 位于 `RemoveFiles` 之前、`ConfigureService` 位于 `InstallServices` 之后、`Registry`/`RemoveRegistry` 行、`File` 行均符合预期。
- 全量 stage 在 `CompressionLevel="none"` 下完成 MSI 构建（362 MB，65 秒），确认所有真实文件可被 WiX 收集且无重复文件名告警；默认 `high` 压缩由 `wixnative.exe smartcab` 执行，构建耗时明显更长。
- `renamehub-service.ps1` 已通过 PowerShell 语法解析；`Status` 为只读，`StopProcesses` 仅按安装目录过滤（已在 stage 目录验证不会结束 `build\bin\Release` 下运行中的开发 Hub）。
- 2026-12-30 第 2 轮发布 ops 实测（详见 [UPGRADE-DOWNGRADE.md](UPGRADE-DOWNGRADE.md) 与 `artifacts/release/install-verification/`）：
  - NSIS 原地 `/S` 覆盖重装（当前安装）：`20261230-184047`，67 PASS / 0 FAIL / 3 SKIP；单卸载项、服务 Running、右键、AppPath、18420、用户数据保留均通过。
  - NSIS→MSI 切换 + MSI `REINSTALL=ALL REINSTALLMODE=vomus` 同版本重装：`20261230-184712`，78 PASS / 1 FAIL / 2 SKIP；唯一 FAIL 为 NSIS 卸载后安装目录残留 1 文件（F-06，文件名未记录）；MSI 重装前后均单卸载项、服务/右键/版本/18420 通过；降级 SKIP（无旧包）。
  - MSI 卸载 + 恢复 NSIS + NSIS `/S` 覆盖：`20261230-185558`，78 PASS / 0 FAIL / 1 WARN / 2 SKIP；MSI 卸载日志 `initial-uninstall-msi.log` 已归档；唯一 WARN 为 MSI 卸载后空目录残留（files=0）；最终状态恢复为 NSIS 0.1.0 + 服务 Running + 18420 健康。
  - 便携/ZIP：`scripts/verify-install-portable.ps1` 对单文件 `/EXTRACT` 与 ZIP 解压版在隔离端口 18432 启动、SPA/Hub/页面/截图校验并清理，结果见 `artifacts/release/portable-verification/`。
  - 代码签名就绪：`scripts/sign-windows-release.ps1 -Action TestFlow` 用自签名**测试证书**（非正式签名）完成 7 个文件（3 包 + 4 组件）签名/时间戳/链验证/清理，原始包哈希未变，见 [SIGNING.md](SIGNING.md) 与 `artifacts/release/signing-verification/20261230-190519/`。
  - 真实跨版本升级/降级仍**未测**（无旧包，未伪造）；Win10 22H2 仍**未测**。

## 限制与风险

- **安全软件干扰**：本机实测 360 安全卫士的主动防御（服务 `ZhuDongFangYu`，过滤驱动 `360FsFlt`/`360Box64`/`360AntiSteal`）会拦截 `rh-service.exe` 启动与新构建的测试 exe，表现为 MSI 安装 `1603` / `1721` 或服务报“找不到文件”。安装/升级前请退出 360 主动防御与托盘，或将安装目录/构建目录/`artifacts\win` 加入信任区；MSI 安装失败时先查 `%TEMP%` 或 `/l*v` 日志中的 1721/1920，再确认安全软件状态。
- **MSI 同版本重装**：已设置 `AllowSameVersionUpgrades="yes"`，同版本重装/修复不会产生双卸载项；如遇早期包造成的多个卸载项，请逐个 `msiexec /x` 卸载后重装。
- 安装包为每机器安装（`%ProgramFiles%\RenameHub`），安装、升级、卸载均需要管理员权限；静默安装需在管理员终端执行。旧版 M0 基线包为每用户安装（`%LOCALAPPDATA%\Programs\RenameHub`），跨安装上下文的旧版不会被 MSI 自动升级，建议先卸载旧版再安装新版。
- 服务以 LocalSystem 运行，仅用于拉起本机 Hub；实际文件操作由以当前登录用户身份运行的 Hub 执行。服务路径固定在安装目录，移动目录后需重新安装或重新注册。
- `AppPath` 同时写 HKLM 与当前用户 HKCU；其他用户使用相对 DLL 目录回退解析 `RenameHub.exe`。若由其他管理员卸载，安装用户的 HKCU `AppPath` 可能残留，但不影响功能。
- 升级/卸载会结束安装目录下的 `RenameHub.exe` 与 `rh-hub.exe`；不会结束其他目录（如开发构建）的 Hub。请先退出 RenameHub 窗口再升级/卸载，避免 MSI FilesInUse 或文件占用。
- **未做代码签名**：当前为未签名测试包（`signing.status=unsigned-test`），正式发布前需要受信任证书与时间戳；签名脚本、证书要求、自签名测试流程与验证步骤见 [SIGNING.md](SIGNING.md)。自签名测试证书不是正式发布签名。
- **NSIS 卸载残留风险**：`20261230-184712` 中 NSIS 卸载后安装目录残留 1 个文件（疑似被 Explorer 加载的 `RenameHubShellExt.dll` 锁定，未证实）；卸载前关闭资源管理器窗口/重启后重试可降低概率，需在最终候选复测。MSI 卸载后可能留下空安装目录（`20261230-185558` WARN）。
