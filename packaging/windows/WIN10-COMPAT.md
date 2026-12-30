# Windows 10 22H2 x64 兼容性清单（COMP-001）

| 项 | 内容 |
|---|---|
| 目标系统 | Windows 10 22H2 x64（OS build 19045），需 ESU/风险确认 |
| 不支持 | Windows 7 / 8 / 8.1 / XP，不另立传统客户端 |
| 当前状态 | **未测试（UNTESTED）**：当前只有 Windows 11 26200 开发机，没有 Windows 10 22H2 实体机或虚拟机 |
| 关联 | `docs/04-M0验证计划_V1.0.md`（COMP-001、PKG-001~008、SVC-001~007、CTX-001~006、WEB-001~009）、`packaging/windows/README.md`、`packaging/windows/UPGRADE-DOWNGRADE.md` |

> **重要：本文件是待执行清单与差异预判，不是“已通过”声明。** 在 Windows 10 22H2 x64 上实际执行并归档证据之前，所有项目状态均为“未测”。不得用 Windows 11 的结果代替 Win10 结论。

## 1. 支持口径与风险

- V1.0 支持 **Windows 10 22H2 x64** 与 **Windows 11 x64**；Win10 22H2 已于 2025-10-14 结束主流支持，需客户确认 ESU 或接受无安全更新风险。
- 安装包为 per-machine（需管理员）；默认安装到 `D:\Program Files\RenameHub`（D: 不存在时回退 `%ProgramFiles%`），MSI 可用 `INSTALLFOLDER` 覆盖。
- 依赖：Electron 45.8.2 运行时（随包自带，不要求系统装 Node/Go/.NET/Python）；`rh-hub.exe`、`rh-service.exe`、`RenameHubShellExt.dll` 均为 x64 原生组件。
- 未签名测试包：Win10 上 SmartScreen/Defender 可能弹出“未知发布者”提示；正式发布必须签名。

## 2. 兼容性矩阵与检查项

| 领域 | 检查项 | 预期（基于 Win11 实测与实现） | Win10 22H2 实测 | 备注 / 风险 |
|---|---|---|---|---|
| 安装 | NSIS `RenameHub-<版本>-setup.exe` 交互安装 | 成功；写服务/右键/快捷方式/卸载项 | 未测 | UAC、D: 回退、Defender 扫描 |
| 安装 | NSIS 静默安装/卸载 `setup.exe /S`、`Uninstall.exe /S` | 无交互；退出码正确；无残留 | 未测 | 需管理员终端 |
| 安装 | MSI `msiexec /i ... /qn` 安装/卸载 | 成功；服务/右键/AppPath 正确 | 未测 | MSI 5.0 内置；`optional-dlls` 见 §4 |
| 安装 | 单文件便携 `/EXTRACT` / ZIP 解压运行 | 不写系统目录；可启动；可清理 | 未测 | 不默认注册服务/右键 |
| 安装 | 五包版本一致（界面/服务/日志/manifest） | 均为 `VERSION` 值 | 未测 | 当前无 `release-manifest.json` |
| 服务 | `RenameHubAgent` 安装、Running、延迟自动启动 | 预期支持（Vista+ 的 delayed-auto） | 未测 | `sc qc` 显示 `AUTO_START (DELAYED)` |
| 服务 | SCM 失败重启 5s/10s/30s | 预期支持 | 未测 | `sc qfailure` |
| 服务 | 重启系统后自启（SVC-001） | 预期支持 | 未测 | 需重启测试机 |
| 服务 | 结束 Hub/引擎进程后守护拉起（SVC-002） | 预期支持；有次数限制 | 未测 | 观察 `C:\ProgramData\RenameHub\service\service.log` |
| 服务 | 关闭自启后重启不启动（SVC-003） | 预期支持 | 未测 | `sc config ... start= disabled` |
| 服务 | 非管理员便携注册服务（SVC-005） | 明确报错、退出码 5 | 未测 | `renamehub-service.ps1` 行为 |
| 服务 | 服务停止/卸载后无孤儿进程（SVC-007） | 预期支持 | 未测 | 检查 `RenameHub.exe`/`rh-hub.exe` |
| 右键 | 单文件右键出现“使用 RenameHub 重命名”（CTX-001） | HKLM 经典动词；Win10 经典菜单直接显示 | 未测 | Win10 无 Win11 新菜单“显示更多选项”层级 |
| 右键 | 多选 10 个文件（CTX-002） | 一次调用传递全部路径 | 未测 | `verify-shell-context-menu.ps1` 不覆盖多选，需 Explorer 手工/UI 自动化 |
| 右键 | 文件夹/驱动器/背景入口（CTX-003） | 文件夹与驱动器由 `Directory`/`Drive` 动词覆盖；背景入口未实现（经典 `Directory\Background` 未注册） | 未测 | 背景入口是已知缺口，需确认是否纳入 V1.0 |
| 右键 | Explorer 稳定性（CTX-004） | 修复后引用计数正确；Win11 25H2 通过 4 轮生命周期与连续打开测试 | 未测 | Win10 Explorer/COM 行为需复核；检查 Application Error/WER 事件 |
| 右键 | 禁用/卸载后入口消失（CTX-005） | `UnregisterContextMenu` 清理 HKLM/HKCU | 未测 | 需重启 Explorer 或新开窗口确认 |
| 右键 | 经典菜单显示（CTX-006） | Win10 直接在经典菜单显示；Win11 默认在“显示更多选项” | 未测 | Win10 预期优于 Win11 |
| 本机 Web | 启动 Hub 打开 `http://127.0.0.1:18420/`（WEB-001） | 加载 SPA，显示版本/模式/Hub 状态 | 未测 | 使用 Edge/Chrome 最新版；不依赖 WebView2 |
| 本机 Web | 盘符/目录浏览、最小规则闭环（WEB-002/005/006） | Win11 已验证 | 未测 | 路径/权限/长路径差异 |
| 本机 Web | 默认只监听回环（WEB-003） | `127.0.0.1:18420` | 未测 | 用 `netstat -ano`/`Get-NetTCPConnection` 核对 |
| 本机 Web | 无登录/伪造 Origin 拒绝（WEB-004） | 仅回环 Origin 允许 | 未测 | 见 `LAN-ACCESS.md` |
| 本机 Web | 局域网开关（WEB-007） | 默认关闭；当前 Hub 仅支持回环，开启会回退并记录 | 未测 | Hub 层待接线；见 `LAN-ACCESS.md` |
| 带宽/性能 | 大目录只读扫描、预览、执行/撤销 | Win11 开发机有 H: 只读采样与合成执行基线 | 未测 | Win10 机器 CPU/磁盘/Defender 不同；需用 `RENAME_BENCH_ROOT` 在独立测试卷/副本上跑 |
| 升级/降级 | 同版本重装、MSI 阻止降级、NSIS 覆盖降级 | 脚本已实现；未执行 | 未测 | 见 `UPGRADE-DOWNGRADE.md` |
| 卸载 | 清理服务/右键/自启/快捷方式；保留用户数据 | Win11 手工验证通过 | 未测 | 检查 `%APPDATA%\RenameHub` 等保留 |
| 安全 | 日志/证据无口令/token/Cookie | 脚本已脱敏；健康响应无 token | 未测 | 见 `docs/05` |
| 安全 | Defender/AV 扫描与误报 | 未签名包可能提示 | 未测 | 记录 Defender 版本/结果/误报处理 |

## 3. 与 Windows 11 的预期差异

1. **右键菜单层级**：Win11 默认新菜单把经典 `IExplorerCommand` 条目放入“显示更多选项”；Win10 22H2 直接在经典右键菜单显示（`ExplorerCommandHandler` 注册在 `*\shell`、`Directory\shell`、`Drive\shell`）。Win10 上应更直接，但仍需实测 Explorer 是否加载 `RenameHubShellExt.dll`。
2. **Explorer 版本与 COM 行为**：Win10 22H2 Explorer 与 Win11 25H2 的 `IExplorerCommand`/`Shell.Application` 行为可能不同；需重跑 `verify-shell-context-menu.ps1` 并观察 Application Error/WER。
3. **Win10 无“显示更多选项”/新菜单**：不会出现 Win11 新菜单兼容问题；但 Win10 上 `Shell.Application` 的 `Verbs()` 顺序/标题可能不同，脚本按注册表 `MUIVerb` 比对，不依赖顺序。
4. **PowerShell 5.1**：Win10 22H2 自带 Windows PowerShell 5.1；脚本均为 ASCII-only 并已用 PSParser 5.1 校验。Win10 上需确认执行策略（用 `-ExecutionPolicy Bypass`）。
5. **`tar.exe`**：Win10 1803+ 自带 `bsdtar`，22H2 可用；Office OOXML 元数据读取依赖它。
6. **Defender/ASR**：Win10 22H2 的 Defender 规则可能与 Win11 不同；未签名安装包/脚本可能被拦截；需记录并评估签名/排除项（不得建议关闭安全软件）。
7. **长路径/大小写/权限**：Win10 与 Win11 同 NTFS，但 `LongPathsEnabled` 默认状态、UAC/共享权限可能不同；测试含长路径、Unicode、只读/锁文件。
8. **D: 盘回退**：安装器默认 `D:\Program Files\RenameHub`，Win10 测试机若没有 D: 会回退 `%ProgramFiles%`；需分别验证或记录实际路径。
9. **MSI `optional-dlls`**：构建机 Win11 上 MSI 对 `d3dcompiler_47.dll`/`vulkan-1.dll` 报 1310，故以 `.payload` 形式放入 `optional-dlls/`；Win10 上通常可正常安装，但需确认 Electron 缺少这两个 DLL 时是否仍可启动（Win11 已实测可启动）。
10. **Windows 10 ESU/更新状态**：无 ESU 的 22H2 可能缺少最新根证书/安全更新，影响 HTTPS 反代/签名校验；测试前记录系统更新与 ESU 状态。
11. **性能**：Win10 测试机若为 HDD/低内存，500GB 级扫描耗时与 Win11 开发机（i5-7500/16GB/HDD H:）不同；需按 `RENAME_BENCH_ROOT` 独立测试卷/合成数据记录，不得用 H: 生产目录做写测试。
12. **服务账户**：服务以 LocalSystem 运行仅用于拉起 Hub；实际文件操作由登录用户会话 Hub 执行；Win10 上需验证用户登录/注销/切换会话（SVC-004）。

## 4. 已知未实现/未测边界（不写成通过）

- **Windows 10 22H2 全部用例未测**（无机器/VM）。
- **背景右键入口**：安装包当前只注册文件、文件夹、驱动器三类动词，未注册 `Directory\Background`；若 V1.0 要求“目录空白处右键”，需补实现与测试（Win10/Win11 均需）。
- **MSIX/稀疏包**：未实现，不在 V1.0 阻塞项。
- **500GB+ 全量执行/撤销**：无独立测试卷；仅有只读采样与合成执行基线。
- **暂停/继续/取消**、后台定时/监视调度 UI、Webhook、AI 规则助手等不在 M0 范围。
- **代码签名/SBOM/许可证审查**：未完成；Win10 上 SmartScreen/AV 行为因此无法代表正式发布状态。
- **`release-manifest.json`**：尚不存在；五包版本一致性证据待补。

## 5. Win10 22H2 验证步骤（在 Win10 机器上执行）

前置：准备干净的 Windows 10 22H2 x64（build 19045）机器/VM，管理员账户；记录 OS build、ESU 状态、Defender 版本、磁盘/CPU/内存；确认无旧版 RenameHub 残留；准备 `artifacts/win/` 四个包与 `SHA256SUMS.txt`。

```powershell
# 0. 记录环境与包哈希
Get-ComputerInfo | Select-Object WindowsProductName,WindowsVersion,OsBuildNumber,OsArchitecture
Get-FileHash .\artifacts\win\* -Algorithm SHA256
Get-Content .\artifacts\win\SHA256SUMS.txt

# 1. 干净机安装（管理员；先 NSIS 或 MSI 之一，分别记录）
powershell -NoProfile -ExecutionPolicy Bypass -File .\artifacts\win\RenameHub-0.1.0-setup.exe
# 或
msiexec /i .\artifacts\win\RenameHub-0.1.0.msi /qn /norestart /l*v .\artifacts\release\install-verification\win10-msi-install.log

# 2. 只读采集安装证据（服务/SCM/右键/注册表/进程/Hub/日志/事件日志）
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\verify-install-uninstall.ps1 -Mode Collect

# 3. 右键验证（HKLM 注册 + Shell.Application 枚举/调用 + dump；不启动桌面端）
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\verify-shell-context-menu.ps1

# 4. 本机 Web（Edge/Chrome 打开 http://127.0.0.1:18420/）
#    记录版本/构建号、盘符/目录、预览->执行->撤销；核对只监听 127.0.0.1：
netstat -ano | findstr :18420

# 5. 服务/自启/守护
sc.exe qc RenameHubAgent
sc.exe qfailure RenameHubAgent
# 重启系统后再次采集；结束 rh-hub.exe 观察守护拉起；记录 service.log 与 SCM 事件

# 6. 升级/降级（见 UPGRADE-DOWNGRADE.md；管理员）
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\verify-install-upgrade.ps1 -PackagePath .\artifacts\win\RenameHub-0.1.0.msi -DryRun
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\verify-install-upgrade.ps1 -PackagePath .\artifacts\win\RenameHub-0.1.0.msi -Execute

# 7. 卸载并验证无残留、用户数据保留（管理员）
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\verify-install-uninstall.ps1 -Mode Uninstall -ConfirmDestructive

# 8. 便携包（单文件 /EXTRACT 与 ZIP 解压）启动；不写系统目录；可清理
# 9. 性能基线（独立测试卷/副本；不要用生产目录做写操作）
$env:RENAME_BENCH_ROOT = '<独立测试卷或受控子目录>'
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\bench-large-dir.ps1 -Quick
```

证据归档：`artifacts/release/install-verification/<时间戳>/`、`artifacts/release/shell-verification/<时间戳>/`、`artifacts/bench/`；按 `docs/05` 脱敏后提交平台（不提交包体/脚本/凭据）。

## 6. 通过条件（COMP-001）

1. MSI、NSIS 在 Win10 22H2 x64 上安装/启动/卸载成功，退出码正确，无残留服务/右键/AppPath/进程。
2. `RenameHubAgent` 延迟自启、失败重启、守护拉起、重启系统自启可复现；用户会话 Hub 正常。
3. 经典右键：单文件、多选、文件夹、驱动器入口可用；Explorer 无崩溃/重启；卸载后入口消失。
4. 本机 Web：SPA 加载、盘符/目录浏览、最小预览→执行→撤销闭环；默认仅回环；未授权/伪造 Origin 被拒绝。
5. 单文件便携与 ZIP 便携可启动、不写系统目录、可清理。
6. 升级/降级行为与 MSI/NSIS 预期一致；无残留；用户数据保留。
7. 记录与 Win11 的差异、失败项、未测项；失败项不得写成通过。

## 7. 当前结论

**未测。** 在获得 Windows 10 22H2 x64 测试环境并完成上述步骤前，不能声明 COMP-001 通过，也不能把 V1.0 的 Win10 支持口径当作已验证事实。需要 lead/验收方准备 Win10 22H2 x64 机器或 VM，并确认 ESU/风险口径。
