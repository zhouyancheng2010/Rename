# RenameHub 升级 / 降级验证说明（DEP-009）

| 项 | 内容 |
|---|---|
| 适用版本 | `0.1.0`（版本唯一来源：仓库根 `VERSION`） |
| 脚本 | `scripts/verify-install-upgrade.ps1`、`scripts/verify-install-uninstall.ps1`、`scripts/install-verify-common.ps1` |
| 证据目录 | `artifacts/release/install-verification/<时间戳>/` |
| 当前状态 | **2026-12-30 已在开发机执行真实同版本重装/修复与 MSI 卸载/恢复**：NSIS 原地 `/S` 覆盖、MSI 干净安装 + `REINSTALL=ALL REINSTALLMODE=vomus` 同版本重装、MSI 卸载、NSIS 恢复均已实测并归档；当前 `artifacts/win/` 只有 `0.1.0`，没有旧包，**降级步骤如实记为 `SKIP`**；真实跨版本升级仍未测 |

> 本文描述验证方案、已执行结果与限制，**不代表升级/降级已经通过验收**。真实结果以 `artifacts/release/install-verification/<时间戳>/summary.md` / `result.json` 为准；最终候选需在干净提交重建的包体上重跑。

## 1. 安装包行为基线

| 安装形态 | 同版本重装 / 覆盖 | 真正升级到更高版本 | 降级到更低版本 |
|---|---|---|---|
| MSI（`RenameHub-<版本>.msi`） | `msiexec /i ...` 进入维护/修复；脚本追加 `REINSTALL=ALL REINSTALLMODE=vomus` 强制重装文件并重跑自定义动作 | `MajorUpgrade` 按固定 `UpgradeCode`（`7F3D5A2E-6B4C-4E8A-9C1D-2A7B8C9D0E1F`）检测旧产品并替换 | **默认阻止**：`<MajorUpgrade DowngradeErrorMessage="已安装更新版本的 RenameHub，请先卸载后再安装。"/>`，`msiexec` 返回 1603/1638，并保留当前版本 |
| NSIS（`RenameHub-<版本>-setup.exe`） | `setup.exe /S` 覆盖安装（先停旧服务、清旧右键、结束安装目录进程） | 与覆盖安装相同，无版本号比较 | **允许覆盖**（NSIS 没有版本守卫），安装后版本变为旧包版本 |
| 单文件便携 / ZIP 便携 | 不涉及服务/右键升级；替换目录或重新解压即可 | 替换目录后重新运行；已注册服务/右键需先 `UnregisterAll` 再 `RegisterAll` | 同左；服务路径固定为安装目录，移动目录后需重新注册 |

安装包注册与清理细节见 [README.md](README.md)（`installer.nsi`、`renamehub.wxs`、`renamehub-service.ps1`）。

## 2. 验证脚本用法

### 2.1 升级/降级：`scripts/verify-install-upgrade.ps1`

脚本默认是 **Dry-Run**：只打印当前状态与计划步骤，不卸载、不安装、不改注册表/服务。必须同时显式传入 `-Execute` 才会执行破坏性步骤，且需要管理员 PowerShell。

```powershell
# 1) 只读计划（安全，可随时执行）
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\verify-install-upgrade.ps1 `
  -PackagePath .\artifacts\win\RenameHub-0.1.0.msi

# 2) 执行：卸载现有安装 -> 干净安装目标包 -> 同版本重装/升级 -> 校验 -> 降级检查（如有旧包）-> 恢复
#    需管理员终端；会短暂停止 RenameHubAgent 和 18420 本机 Hub；不触碰 18081 控制面
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\verify-install-upgrade.ps1 `
  -PackagePath .\artifacts\win\RenameHub-0.1.0.msi -Execute

# 3) 原地升级（不先卸载当前安装）
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\verify-install-upgrade.ps1 `
  -PackagePath .\artifacts\win\RenameHub-0.1.0-setup.exe -SkipUninstall -Execute

# 4) 显式指定旧包做降级校验（旧包必须与目标包同类型、版本更低）
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\verify-install-upgrade.ps1 `
  -PackagePath .\artifacts\win\RenameHub-0.1.0.msi `
  -PreviousPackagePath .\artifacts\win\RenameHub-0.0.9.msi -Execute

# 5) 只读采集当前安装/服务/右键/注册表/进程/Hub/日志证据
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\verify-install-uninstall.ps1
```

参数说明：

| 参数 | 说明 |
|---|---|
| `-PackagePath` | 目标安装包：`RenameHub-<版本>-setup.exe` 或 `RenameHub-<版本>.msi`；`-Execute` 时必填 |
| `-PackageKind` | `Auto`（默认，按扩展名/文件名识别）、`Nsis`、`Msi` |
| `-PreviousPackagePath` | 可选旧包；不传时脚本在 `artifacts/win/` 自动寻找同类型、版本低于目标包的最新旧包 |
| `-PreviousPackageKind` | 旧包类型，默认 `Auto` |
| `-InstallDir` | 可选安装目录；不传时使用安装器默认/注册表记录（本机 NSIS/MSI 默认 `D:\Program Files\RenameHub`，D: 不存在时回退） |
| `-Execute` | 真正执行；不加则等同 `-DryRun` |
| `-DryRun` | 强制只读计划；与 `-Execute` 互斥 |
| `-SkipUninstall` | 跳过“先卸载现有安装”，用于原地覆盖/升级验证 |
| `-SkipRestore` | 降级成功后不恢复目标版本（默认恢复并再次校验） |
| `-SkipIsolatedHub` / `-SkipEventLog` | 跳过隔离 Hub 校验 / 事件日志采集 |
| `-HubPort` | 本机 Hub 健康检查端口，默认 `18420` |
| `-TimeoutSeconds` | 等待服务/Hub 恢复的超时，默认 `240` |
| `-EvidenceDir` | 自定义证据目录（必须在仓库内）；默认 `artifacts/release/install-verification/<时间戳>/` |

执行流程（`-Execute`）：

1. **基线快照**：版本、服务/SCM（`sc query/qc/qfailure`、注册表 Start/DelayedAutostart/ImagePath）、右键 HKLM/HKCU、AppPath、卸载项、进程、18420 健康与监听进程、安装目录关键文件哈希、用户数据目录。
2. **初始卸载**（除非 `-SkipUninstall`）：自动识别 MSI 产品码或 NSIS `Uninstall.exe`，静默卸载，等待服务与 `RenameHub.exe` 消失，并校验卸载干净（服务/SCM 键/卸载项/右键/AppPath/快捷方式/安装目录/用户数据保留）。
3. **干净安装**目标包；等待服务 Running 且 18420 健康；记录 `after-install` 快照并执行安装校验。
4. **同版本重装/升级**：MSI 用 `REINSTALL=ALL REINSTALLMODE=vomus` 维护安装；NSIS 再次 `/S` 覆盖；记录 `after-upgrade`，执行服务/SCM/右键/AppPath/版本/Hub/残留校验。
5. **降级检查**（有旧包时）：安装旧包并记录 `after-downgrade`。
   - MSI：预期被 `MajorUpgrade` 阻止（1603/1638），当前版本保持完整；脚本随后校验当前安装仍健康。若意外允许降级，记 `WARN` 并恢复目标包。
   - NSIS：预期覆盖成功且版本变为旧版本；脚本校验旧版本服务/右键/AppPath/Hub 后，再安装目标包恢复。
   - 无旧包：记 `DOWNGRADE = SKIP` 并写明原因，**不写成通过**。
6. **最终状态**：确认目标版本、服务 Running、Hub 健康、仅一个卸载项；写出 `result.json`、`summary.md`、各阶段 `*-state.json` 与原始 `sc`/注册表/进程/Hub/文件/日志/事件日志/msiexec 日志。

### 2.2 安装/卸载证据：`scripts/verify-install-uninstall.ps1`

- `-Mode Collect`（默认）：**纯只读**，采集当前安装/服务/右键/注册表/进程/Hub/文件版本/日志/事件日志，写入 `artifacts/release/install-verification/<时间戳>/`。本机已执行一次，结果见第 5 节。
- `-Mode Install` / `Uninstall` / `InstallThenUninstall`：需要 `-ConfirmDestructive` 和管理员权限；`Install` 会先卸载已存在的安装（除非 `-SkipPreUninstall`）再安装并校验；`Uninstall` 卸载并校验无残留与用户数据保留。
- `-DryRun`：只打印计划，不做任何修改。

## 3. 升级 / 降级注意事项

1. **同版本重装不是版本升级**：MSI 同版本是维护/修复（`REINSTALL`），NSIS 是覆盖安装；真正的版本升级必须使用更高版本号且 `UpgradeCode` 相同的 MSI，或直接覆盖的 NSIS 新包。当前仓库只有 `0.1.0`，因此“升级到更高版本”只能等下一个版本包产出后验证。
2. **MSI 降级默认被阻止**：`MajorUpgrade` 会在安装旧版 MSI 时失败并保留当前版本，这是预期安全行为。若必须降级，先卸载当前 MSI，再安装旧版 MSI；或使用 NSIS 覆盖（但会留下 MSI 卸载项，需先清理旧 MSI，禁止混装）。
3. **不要跨安装类型使用 `-SkipUninstall`**：当前机器是 MSI 安装；若用 NSIS 安装包直接覆盖，会同时留下 MSI 产品项和 NSIS 卸载项（脚本的残留检查会失败）。跨类型切换请先卸载现有安装（脚本默认会先卸载）。
4. **旧 per-user 版本不自动迁移**：早期 `%LOCALAPPDATA%\Programs\RenameHub` 安装与当前 per-machine 安装上下文不同，升级前应手工卸载旧版。
5. **升级/卸载会中断本机 Hub**：安装器/卸载器会停止 `RenameHubAgent`、结束安装目录下的 `RenameHub.exe` / `rh-hub.exe`，18420 会短暂不可用；18081 控制面不受影响。请先退出 RenameHub 窗口，避免文件占用导致 `FilesInUse` 或残留。
6. **不要同时运行两个安装器/卸载器**：`msiexec` 返回 1618 表示另一个安装正在进行；等待后重试。
7. **用户数据默认保留**：`%APPDATA%\RenameHub`、`%LOCALAPPDATA%\RenameHub\data`、`C:\ProgramData\RenameHub\service` 不会被卸载器删除；验证脚本只检查其保留情况，不删除。需要彻底清理时手工删除。
8. **旧安装目录残留**：若历史安装使用过不同目录（例如自定义 `INSTALLFOLDER` 或旧 per-user 目录），升级不会自动删除旧目录；脚本会检查旧目录是否仍含 `RenameHub.exe` 并报残留。
9. **HKCU AppPath 残留**：由其他管理员账户安装/卸载时，安装用户的 HKCU `AppPath` 可能残留；不影响机器级功能，但属于已知边界。
10. **服务路径**：`RenameHubAgent` 的 `ImagePath`、`HubExe`、`WebRoot` 固定在安装目录；升级前后应核对指向新目录且文件存在；便携目录移动后必须重新注册。
11. **版本一致性**：`VERSION`、`resources/app/package.json`、`RenameHub.exe` 文件版本、`HKLM\Software\RenameHub\Version`（MSI）、卸载项 `DisplayVersion`、运行中 Hub `/api/v1/health` 的 `version` 必须一致；脚本逐项检查。
12. **SHA256**：脚本会校验 `artifacts/win/SHA256SUMS.txt` 中对应包的哈希；不一致直接拒绝执行。
13. **代码签名**：当前包为未签名测试包；正式发布前必须签名，升级/降级验证也应在签名包上重跑。
14. **Windows 10 22H2**：尚未在 Win10 上验证安装/升级/降级，见 [WIN10-COMPAT.md](WIN10-COMPAT.md)。

## 4. 降级校验的当前状态与补测方法

- 现状：`artifacts/win/` 只有 `0.1.0` 的 MSI/NSIS/便携包，没有更旧版本；**本次没有真实降级证据**。三次实测（`20261230-184047`、`20261230-184712`、`20261230-185558`）的降级步骤均输出 `DOWNGRADE = SKIP`、`RESTORE = SKIP`，并在 `summary.md` 的 Notes 中说明原因。
- **未伪造旧版本包**：没有修改 `ProductVersion`/复制包体生成“0.0.9”假包；降级与真实跨版本升级都需要真实旧版本包才能产生可复核证据，当前如实记为未测/SKIP。
- 补测步骤：
  1. 将旧版本同类型包放入 `artifacts/win/`（例如 `RenameHub-0.0.9.msi` 或 `RenameHub-0.0.9-setup.exe`），或通过 `-PreviousPackagePath` 指定。
  2. 确认旧包版本低于目标包、类型相同、文件名包含版本号。
  3. 先运行 `-DryRun` 确认计划中的“Downgrade check”识别到旧包。
  4. 管理员终端运行 `-Execute`；检查 `summary.md` 中 `DOWNGRADE-*` 与 `RESTORE-*` 行。
  5. 若 MSI 降级被阻止：预期 `DOWNGRADE-EXIT = PASS`、`DOWNGRADE-CURRENT-INTACT = PASS`、`AFTER-DOWNGRADE-*` 全部通过、`RESTORE = SKIP`。
  6. 若 NSIS 降级成功：预期 `DOWNGRADE-EXIT/VERSION/SERVICE/HUB-HEALTH/CONTEXT-MENU/APPPATH` 通过，随后 `RESTORE-*` 通过且最终版本回到目标包版本。

## 5. 已执行的验证（2026-12-30，开发机 Windows 11 26200）

| 验证 | 命令 | 结果 | 证据 |
|---|---|---|---|
| 脚本语法（PSParser，PowerShell 5.1） | 解析 `install-verify-common.ps1`、`verify-install-uninstall.ps1`、`verify-install-upgrade.ps1` | 全部 `PARSE_OK` | 终端记录 |
| 安装/卸载脚本 Dry-Run | `verify-install-uninstall.ps1 -Mode Collect -DryRun` | 退出 0；正确识别当前 MSI 安装、服务 Running、延迟自启、右键、AppPath、卸载项、18420 健康 | 终端记录 |
| 只读采集（Collect） | `verify-install-uninstall.ps1 -Mode Collect` | **23 PASS / 0 FAIL / 0 WARN / 0 SKIP / 1 INFO**，退出 0；耗时约 33 秒 | `artifacts/release/install-verification/20261230-153658/` |
| 升级/降级 Dry-Run | `verify-install-upgrade.ps1 -PackagePath .\artifacts\win\RenameHub-0.1.0.msi` | 退出 0；识别 MSI、SHA256 与 `SHA256SUMS.txt` 一致；计划先卸载再装、同版本重装、降级 `SKIP`（无旧包） | 终端记录 |
| NSIS 原地覆盖重装 | `verify-install-upgrade.ps1 -PackagePath .\artifacts\win\RenameHub-0.1.0-setup.exe -SkipUninstall -Execute`（HEAD `842e0c0`，dirty=0） | **PASS：67 PASS / 0 FAIL / 0 WARN / 3 SKIP / 4 INFO**；两次 `/S` 覆盖均 exit 0（94.4s、107.7s）；单卸载项 `RenameHub(0.1.0)`；服务 Running/延迟自启/失败重启；HKLM 右键 3 动词、HKCU 干净；AppPath 正确；18420 健康（`2b278be`）；用户数据保留；降级 SKIP（无旧包） | `artifacts/release/install-verification/20261230-184047/` |
| NSIS→MSI 切换 + MSI 同版本重装 | `verify-install-upgrade.ps1 -PackagePath .\artifacts\win\RenameHub-0.1.0.msi -Execute`（HEAD `842e0c0`，dirty=12） | **78 PASS / 1 FAIL / 0 WARN / 2 SKIP / 4 INFO**；NSIS 卸载 exit 0（58.5s）；MSI 干净安装 exit 0（65.6s）；MSI `REINSTALL=ALL REINSTALLMODE=vomus` exit 0（59.1s）；重装前后均单卸载项 `{E7FB9494-95F7-475E-9EF8-432187B2983C}(0.1.0)`、服务/右键/AppPath/版本/18420 全 PASS；降级 SKIP。**唯一 FAIL：NSIS 卸载后 `D:\Program Files\RenameHub` 残留 1 个文件（文件名未记录，疑似被 Explorer 加载的 `RenameHubShellExt.dll` 锁定；未证实）** | `artifacts/release/install-verification/20261230-184712/` |
| MSI 卸载 + 恢复 NSIS + NSIS 覆盖重装 | `verify-install-upgrade.ps1 -PackagePath .\artifacts\win\RenameHub-0.1.0-setup.exe -Execute`（HEAD `842e0c0`，dirty=24） | **PASS：78 PASS / 0 FAIL / 1 WARN / 2 SKIP / 4 INFO**；MSI 卸载 exit 0（125.2s，`initial-uninstall-msi.log` 已归档）；服务/右键/AppPath/卸载项/快捷方式/文件清理 PASS；NSIS 安装 exit 0（124.4s）+ `/S` 覆盖 exit 0（97.6s）；最终 NSIS 0.1.0、单卸载项、服务 Running、18420 健康；降级 SKIP。**唯一 WARN：MSI 卸载后安装目录为空目录残留（files=0）** | `artifacts/release/install-verification/20261230-185558/` |
| 真实跨版本升级 / 降级 | 需要高于/低于 `0.1.0` 的真实旧包 | **未测**：无旧包；未伪造包体。MSI `MajorUpgrade` 预期阻止降级、NSIS 预期覆盖，均未实测 | — |
| Windows 10 22H2 | — | **未测**（无 Win10 机器） | — |

当前机器最终状态（2026-12-30 19:02 恢复后）：**NSIS 安装**，版本 `0.1.0`，`D:\Program Files\RenameHub`，`RenameHubAgent` Running、延迟自动启动、失败重启 5s/10s/30s，HKLM 经典右键（文件/文件夹/驱动器），HKLM/HKCU AppPath 正确，HKCU 无右键残留，仅一个卸载项 `RenameHub(0.1.0)`，18420 由已安装 `rh-hub.exe` 提供且健康（`version=0.1.0`、`git_commit=2b278be`）。

补充历史事实：`20261230-182107` 只读采集曾发现 **2 个卸载项**（`AllowSameVersionUpgrades` 修复前的 MSI 同版本重装残留）；`renamehub.wxs` 增加 `AllowSameVersionUpgrades="yes"`（提交 `842e0c0`，18:40）后重建的 MSI（18:26 构建，已含该修复）在 `20261230-182820`（23 PASS）与 `20261230-184712`（重装后）均只保留 1 个卸载项。

## 6. 限制与未测项（不得写成通过）

- **真实跨版本升级未测**：只有 `0.1.0`，没有更高版本包；同版本 MSI 重装是维护/修复（`REINSTALL`），不是版本升级。
- **降级未实测**：无旧版本包，`DOWNGRADE=SKIP`；未伪造旧包。MSI 降级阻止与 NSIS 覆盖降级仅为基于实现的预期。
- **NSIS 卸载残留 1 文件（F-06）**：`20261230-184712` 中 NSIS 卸载后安装目录残留 1 个文件；文件名未记录，疑似 `RenameHubShellExt.dll` 被 Explorer 加载锁定；需定位并复测（可在卸载前关闭 Explorer/重启后重试），不得写成完全通过。
- **MSI 卸载后空目录残留**：`20261230-185558` 中 MSI 卸载后 `D:\Program Files\RenameHub` 为空目录（files=0），脚本记为 WARN；所有文件/服务/右键/AppPath/卸载项/快捷方式均已清理。
- **360 主动防御**：本机 MSI 早期 1603/1721 失败与 360 主动防御拦截有关；本轮测试时 360 已退出。360 开启状态与干净环境仍需复测。
- **开发机环境**：当前为 Windows 11 26200 开发机，存在开发构建、其他工具和用户数据，可能与干净机行为不同；`20261230-184712` 与 `20261230-185558` 运行期间工作区 dirty（第 2 轮并行开发中）。
- 未在干净 Windows 11 机器上验证；未在 Windows 10 22H2 x64 上验证。
- 安装包未签名（`unsigned-test`）；签名流程见 `SIGNING.md`；SmartScreen/AV 行为未测。
- 服务守护/重启恢复（SVC-001/002）不在本脚本自动执行范围内，需单独验证。
- 证据为本地开发证据，不构成 AcceptanceHub 验收或签字；最终候选需在干净提交重建的包体上重跑。

## 7. 建议 lead 执行的命令

```powershell
# A. 只读现状（随时可跑；不会停服务/改安装）
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\verify-install-uninstall.ps1

# B. 升级/降级计划检查（只读）
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\verify-install-upgrade.ps1 -PackagePath .\artifacts\win\RenameHub-0.1.0.msi

# C. 真实同版本重装/修复 + 降级检查（管理员；默认会先卸载当前安装，18420 短暂中断）
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\verify-install-upgrade.ps1 -PackagePath .\artifacts\win\RenameHub-0.1.0.msi -Execute

# D. 仅原地覆盖（不卸载当前安装；适合 NSIS 覆盖重装）
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\verify-install-upgrade.ps1 -PackagePath .\artifacts\win\RenameHub-0.1.0-setup.exe -SkipUninstall -Execute

# E. 安装 -> 校验 -> 卸载 -> 校验（管理员；结束后为未安装状态）
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\verify-install-uninstall.ps1 -Mode InstallThenUninstall -PackagePath .\artifacts\win\RenameHub-0.1.0.msi -ConfirmDestructive
```
