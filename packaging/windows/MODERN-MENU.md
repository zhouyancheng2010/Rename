# RenameHub Windows 11 现代右键菜单与经典右键边界（UI-005 / UI-004）

> 范围：`engine/shell/**`、`engine/tests/shell_ext_test.cpp`、`packaging/windows/msix/**`、`scripts/shell-modern-*.ps1`、本文件。
> 基线：`936756d`（未提交 git）。当前安装状态 `D:\Program Files\RenameHub`（NSIS 0.1.0）与 18420/18081 服务未改动；所有测试均使用临时外部目录、HKCU 临时 verb/CLSID 覆盖与测试证书，并已清理。

## 1. 结论摘要

- **Windows 11 一级/现代右键菜单可行**：采用**稀疏 MSIX 包**（package identity + external location）+ 现有 `RenameHubShellExt.dll` 复用同一 CLSID `{6F1D2A3B-4C5E-4A7B-9D8C-1E2F3A4B5C6D}`，在 Win11 build 26200 上实测：文件、文件夹、文件夹背景、驱动器均出现在顶层现代菜单；15 项多选、带空格/中文路径均正确转发到 `--selection-file`。
- **经典菜单边界已补齐**：`Directory\Background\shell\RenameHub`、`MultiSelectModel=Player`、`IObjectWithSite` 背景文件夹回退、HKLM `AppPath` 回退、多选 15 项、驱动器、图标（优先小 ico）、JSON 转义、长路径、启动失败回退均通过自动化验证。
- **现代菜单首次激活较慢**：Explorer 启动打包 COM 代理（`dllhost.exe`）首次约 7–15 s，后续约 2–7 s；期间菜单显示“正在加载…”。处理器本身在 15 ms 内响应（调试日志实测）。这是 AppX/Explorer 激活开销，需作为 UI-005 的风险记录。
- **Windows 10 不适用现代菜单**：保持经典注册表菜单；`AppxManifest.xml` 要求 Win11 22H2（22621+），注册脚本在低版本直接退出并提示。
- 测试证据与限制见 §5、§8；当前环境已恢复（包卸载、测试证书移除、经典菜单 tweak 恢复、临时目录删除）。

## 2. 方案与架构

### 2.1 现代菜单（Win11 22H2+）

```
RenameHubContextMenu-<version>-x64-sparse.msix
  ├─ AppxManifest.xml            (Identity + AllowExternalContent)
  └─ Assets/*.png                (包图标)
外部位置（安装目录，-ExternalLocation）
  ├─ RenameHubShellExt.dll       (IExplorerCommand, CLSID 6F1D2A3B-...)
  ├─ RenameHubShellExt.ico       (GetIcon 优先返回的小图标；可选)
  └─ RenameHub.exe               (清单 Application/@Executable；GetIcon 回退)
```

- 包清单声明 `com:SurrogateServer`（`Path="RenameHubShellExt.dll"`、`ThreadingModel="STA"`）与 `desktop4:FileExplorerContextMenus`：
  - `desktop5:ItemType Type="*"`：文件
  - `desktop5:ItemType Type="Directory"`：文件夹
  - `desktop5:ItemType Type="Directory\Background"`：文件夹背景
  - `desktop10:ItemType Type="Drive"`：驱动器（需要 22621+）
- 所有 ItemType 复用同一 CLSID，与经典菜单共用 `RenameHubShellExt.dll`；无需第二份 COM 实现。
- Explorer 在 `dllhost.exe` 中以包身份激活处理器；`Invoke` 仍写 JSON 选择文件并启动 `RenameHub.exe --selection-file=<path>`（或 dump 模式）。
- 现代菜单与经典注册表菜单**相互独立**：安装/卸载 MSIX 包不会修改 `HKLM/HKCU\Software\Classes\...\shell\RenameHub`；卸载包后经典菜单仍可用。
- 包内不携带应用二进制；`Add-AppxPackage -ExternalLocation <安装目录>` 关联。

### 2.2 经典菜单

注册位置（每机器 HKLM 或每用户 HKCU）：

```
Software\Classes\*\shell\RenameHub
Software\Classes\Directory\shell\RenameHub
Software\Classes\Drive\shell\RenameHub
Software\Classes\Directory\Background\shell\RenameHub
```

每个 verb 写入：

| 值 | 值 |
|---|---|
| `(Default)` / `MUIVerb` | `使用 RenameHub 重命名` |
| `ExplorerCommandHandler` | `{6F1D2A3B-4C5E-4A7B-9D8C-1E2F3A4B5C6D}` |
| `MultiSelectModel` | `Player`（多选不受默认 Document 限制） |

`DllRegisterServer`/`DllUnregisterServer` 已按上述布局写/删 HKCU（含背景与 `MultiSelectModel`）；机器级安装包由 lead 在 NSIS/MSI/`renamehub-service.ps1` 中写入同一布局。`scripts/shell-modern-classic-register.ps1` 是等价的参考/测试脚本（使用 `.NET Registry` 直接写，避免 `*` 被 PowerShell 通配符展开）。

## 3. 经典菜单边界修复（`engine/shell/RenameHubShellExt.cpp`）

| 问题 | 修复 |
|---|---|
| 文件夹背景无入口 | 新增 `Directory\Background\shell\RenameHub` 注册；`Invoke` 在 `IShellItemArray` 为空时通过 `IObjectWithSite` → `IServiceProvider`/`IShellBrowser` → `IShellView` → `IFolderView::GetFolder` 解析当前文件夹；也兼容直接传入 `IShellBrowser` 的宿主。 |
| 多选 >10 / >15 | 所有 verb 写 `MultiSelectModel=Player`；`Invoke` 优先 `GetCount/GetItemAt` 取全部选择，失败再回退 `EnumItems`。 |
| 现代菜单多选只拿到 1 项 | 实测 Explorer 传给现代菜单命令的 `IShellItemArray` 在 15 项选择下 `EnumItems` 只返回右键项，而 `GetCount/GetItemAt` 返回 15 项；处理器改用 `GetCount/GetItemAt` 后现代菜单 15 项转发通过。 |
| 驱动器 | 保留 `Drive\shell\RenameHub`，dump/转发 `C:\` 验证通过。 |
| 图标 | `GetIcon` 优先返回 DLL 同目录的 `RenameHubShellExt.ico`（小文件，避免大 exe 图标提取），否则回退 `ResolveAppPath()`。 |
| 命令转发 | 保持 `--selection-file=<path>`（整参数加引号）；JSON 正确转义 `\`、`"`、控制字符与 UTF-8；选择文件名为 `renamehub-selection-<pid>-<tick>-<seq>.json`，避免碰撞。 |
| 启动失败回退 | 解析不到 `RenameHub.exe` 或 `ShellExecute` 失败时，默认打开 `http://127.0.0.1:18420/#/files`；设置 `RENAMEHUB_SHELL_NO_BROWSER=1`（或 HKCU `ShellNoBrowserFallback`）时返回失败，便于测试/诊断。 |
| AppPath 解析 | 顺序：`RENAMEHUB_APP_PATH`（显式覆盖，设置但不存在则停止，供测试模拟缺失）→ HKCU `Software\RenameHub\AppPath` → HKLM `AppPath` → DLL 同级/上两级 `RenameHub.exe` → `%LOCALAPPDATA%\Programs\RenameHub\RenameHub.exe`。 |
| 长路径/环境变量 | 注册表值、环境变量、模块路径、临时目录改为动态长度，不再固定 2048/MAX_PATH 缓冲。 |
| COM 生命周期 | 保持对象引用计数与模块计数分离；新增 `IObjectWithSite` 的 `m_site` 引用计数；异常在 `Invoke`/`GetIcon`/`DllGetClassObject` 边界捕获。 |
| 诊断 | 调试日志（`RENAMEHUB_SHELL_DEBUG` 或 HKCU `ShellDebugLog`）带 pid/tick；dump 路径支持 HKCU `ShellDumpPath`（包身份下 Explorer/dllhost 不继承测试环境变量）；`ShellTitleOverride` 仅用于隔离测试临时 verb；均不在正常安装中设置。 |

## 4. 安装、卸载与回滚

### 4.1 现代菜单

```powershell
# 1) 构建 + 测试签名（输出 build\shell-modern\package\RenameHubContextMenu-<ver>-x64-sparse.msix）
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\shell-modern-build.ps1

# 生产签名（正式发布必须）：
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\shell-modern-build.ps1 `
  -CertPfx .\release.pfx -CertPassword '<password>' -TimestampUrl http://timestamp.digicert.com `
  -Publisher 'CN=<证书 Subject>'

# 2) 注册（需要管理员：证书信任写入 LocalMachine\TrustedPeople + ACL）
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\shell-modern-register.ps1 `
  -Action Install -ExternalLocation "D:\Program Files\RenameHub"

# 3) 查看状态（只读）
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\shell-modern-register.ps1 -Action Status

# 4) 卸载 / 回滚（可加 -RemoveCertOnUninstall 清理测试证书信任）
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\shell-modern-register.ps1 `
  -Action Uninstall -ExternalLocation "D:\Program Files\RenameHub" -RemoveCertOnUninstall
```

- 证书：自签名测试证书必须被 `LocalMachine\TrustedPeople` 信任；本机实测仅 `CurrentUser\TrustedPeople` 仍报 `0x800B0109`（`CERT_E_UNTRUSTEDROOT`），`LocalMachine\Root` 非必需。生产证书由受信任 CA 签发时脚本检测到签名 `Valid` 会跳过信任步骤。
- ACL：`Install` 为外部目录、`RenameHubShellExt.dll`、`RenameHubShellExt.ico`（若存在）、`RenameHub.exe` 授予 `ALL APPLICATION PACKAGES:(RX)`；`Uninstall` 回滚。实测 `icacls ... /grant "*S-1-15-2-1:(RX)"` 与 `/remove "*S-1-15-2-1"` 生效。
- Explorer 刷新：默认不重启 Explorer。新开的 Explorer 窗口通常能立即看到命令；若旧窗口/旧进程未刷新，脚本提示手动重启 Explorer 或注销重登，也可传 `-RestartExplorer`（会关闭所有 Explorer 窗口）。
- 回滚：卸载包即可恢复经典菜单；不涉及安装目录文件修改（除 ACL 外）。ACL 回滚失败不影响功能，可手工 `icacls <dir>\RenameHubShellExt.dll /remove "*S-1-15-2-1"`。
- 同版本重装：`Install` 会先移除当前用户已注册包再注册；若仍遇 `0x80073CF9`/`0x80073CFB`，提升清单 `Version` 或先手动卸载。

### 4.2 经典菜单（临时测试 / 参考）

```powershell
# 临时 HKCU verb（不触碰 HKLM 安装；HKCU CLSID 覆盖指向测试 DLL）
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\shell-modern-classic-register.ps1 `
  -Action Register -Scope User -VerbName RenameHubTest -Title "RenameHub Classic Test" `
  -DllPath .\build\bin\Release\RenameHubShellExt.dll

# 清理（删除临时 verb 与 HKCU CLSID 覆盖）
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\shell-modern-classic-register.ps1 `
  -Action Unregister -Scope User -VerbName RenameHubTest
```

真实安装的经典注册由 `DllRegisterServer`（HKCU）或 installer（HKLM，由 lead 集成）完成；本脚本只用于隔离验证。

## 5. 验证方法与结果

### 5.1 自动化测试

```powershell
# 1) 处理器自包含套件（临时目录；不写注册表；18 个用例）
.\build\bin\Release\rh_shell_ext_test.exe --suite .\build\bin\Release\RenameHubShellExt.dll
# 2) 生命周期（4 轮加载/卸载 × 32 次对象生命周期）
.\build\bin\Release\rh_shell_ext_test.exe --lifecycle .\build\bin\Release\RenameHubShellExt.dll
# 3) 真实 Explorer + OCR 验证（Modern 需要已注册 MSIX 包；Classic 使用临时 HKCU verb）
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\shell-modern-verify.ps1 `
  -Mode Modern -DllPath .\build\bin\Release\RenameHubShellExt.dll
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\shell-modern-verify.ps1 `
  -Mode Classic -DllPath .\build\bin\Release\RenameHubShellExt.dll
```

`shell-modern-verify.ps1` 通过 UIA 定位窗口/条目、鼠标右键、Windows OCR（zh-Hans）识别菜单项、点击后读取 dump JSON 校验路径；`Modern` 与 `Classic` 分别记录菜单位置与截图。OCR 对中文菜单标题有误识别（例如“使用 RenameHub 重命名”识别为“便 RenameHub 苤 名”），但 `RenameHub`/`Test` 关键词稳定；完整截图留档供人工复核。

### 5.2 实测结果（Windows 11 专业版 build 26200，x64，管理员）

| 项目 | 结果 | 证据/说明 |
|---|---|---|
| 处理器套件 `--suite` | **PASS 18/18** | 单文件、多选 15、文件夹、驱动器、空格/中文/标点、背景（空数组/空指针/直连 IShellBrowser）、无选择 `[]`、选择优先于背景、启动交接（子进程收到 `--selection-file`）、启动失败回退、重复调用、生命周期；`SHELL_EXT_SUITE_OK cases=18` |
| 生命周期 `--lifecycle` | **PASS** | 4 轮 × 32 次；每轮 `DllCanUnloadNow` 为 `S_OK`、`FreeLibrary` 成功 |
| `DllRegisterServer`/`Unregister` | **PASS** | HKCU 写入 `*`/`Directory`/`Drive`/`Directory\Background` 四个 verb + `MultiSelectModel=Player` + CLSID；反注册后 HKCU 清理干净 |
| 现代菜单：文件 | **PASS** | `build\shell-modern-verify\20261230-204641`；dump = 选中文件 |
| 现代菜单：文件夹 | **PASS** | 同上；dump = 选中文件夹 |
| 现代菜单：文件夹背景 | **PASS** | 同上；dump = 当前文件夹 |
| 现代菜单：驱动器 | **PASS** | 同上；dump = `C:\` |
| 现代菜单：多选 15 | **PASS** | 同上；`count=15`（`GetCount/GetItemAt` 修复后） |
| 现代菜单：Explorer 稳定性 | **PASS** | 两次验证 `crashEvents=0`；Explorer 进程未崩溃；无 Application Error/WER 涉及 explorer/RenameHub/dllhost |
| 经典菜单：文件 | **PASS** | `build\shell-modern-verify\20261230-203916`；Shift+右键；dump = 选中文件 |
| 经典菜单：文件夹背景 | **PASS** | 同上；`IObjectWithSite` 回退；dump = 当前文件夹 |
| 经典菜单：多选 15 | **PASS** | 同上；`count=15`；`MultiSelectModel=Player` |
| 经典菜单：驱动器 | **PASS** | 同上；dump = `C:\` |
| 经典菜单：Explorer 稳定性 | **PASS** | `crashEvents=0` |
| 经典菜单 vs 现代菜单位置 | 记录 | 现代：顶层紧凑菜单（截图 `modern-*-menu.png`/`modern-multi15-full.png`）；经典：完整旧式菜单（`classic-*-menu.png`）。Win11 默认经典入口在“显示更多选项”/Shift+右键；启用经典 tweak 时现代菜单被经典菜单替代，包命令仍会出现在经典菜单（与经典 verb 可能重复）。 |
| 现代菜单冷启动耗时 | 记录（风险） | 首次 `GetTitle` 7–15 s；后续 2–7 s；处理器 `DllGetClassObject`→`GetTitle` 约 15 ms（`verify-debug.log`）；菜单期间出现“正在加载…”占位（其他包命令同样如此）。 |
| 当前安装状态 | 未改动 | `D:\Program Files\RenameHub` 文件/HKLM 注册/服务未修改；测试后已恢复 HKCU、证书、tweak、临时目录。 |

证据目录：

- 现代菜单：`build\shell-modern-verify\20261230-204641\`（`result.json`、`summary.md`、`screenshots\modern-*`）
- 经典菜单：`build\shell-modern-verify\20261230-203916\`（`result.json`、`summary.md`、`screenshots\classic-*`）
- 套件/生命周期：本次运行终端输出；`build\bin\Release\RenameHubShellExt.dll`（178688 字节，2026-12-30 20:29:52）、`rh_shell_ext_test.exe`（392192 字节，20:42:11）

### 5.3 实测环境与清理

- 现代菜单验证：临时外部目录 `build\shell-modern-test\ext`（新 DLL + ico + 测试桩 `RenameHub.exe`），临时测试证书 `CN=RenameHub` 信任于 `LocalMachine\TrustedPeople`，per-user 包注册；验证后已卸载包、移除证书信任、删除临时目录。此前还在 `D:\RenameHubModernTest\ext`（本机 D: 盘）做过同样的安装/激活耗时对比（已删除）。
- 经典菜单验证：临时 HKCU verb `RenameHubTest` + HKCU CLSID 覆盖（指向新 DLL），临时标题覆盖 `ShellTitleOverride="RenameHub Classic Test"` 用于区分；期间包未安装；验证后已清理临时键/覆盖。
- 验证期间发现另一 agent/环境留下的“恢复经典右键菜单”tweak（`HKCU\Software\Classes\CLSID\{86ca1aa0-34aa-4e8b-a509-50c905bae2a2}`）并临时移除以验证现代菜单，结束后已恢复原状（空 `InprocServer32` 默认值）。
- 共享桌面上的防火墙提示（`rh-hub.exe` / `rh-hub-lan.exe`，来自其他并行测试）曾干扰前台窗口；脚本通过 OCR 检测并取消提示，未放行任何防火墙规则。非本功能问题。
- 测试证书/私钥已从 `CurrentUser\My` 与所有信任存储移除；`build\shell-modern\package\signing\` 已删除。`build\shell-modern\package\RenameHubContextMenu-0.1.0.0-x64-sparse.msix` 为测试签名产物（`build-info.json` 标记 `TestCertificate=true`），正式发布需重新构建/签名。

## 6. 与 installer 的集成建议（lead）

1. **图标**：将 `engine/shell/RenameHubShellExt.ico` 复制到安装目录为 `RenameHubShellExt.ico`（NSIS `File`/WiX `<File>`/stage 脚本）；`GetIcon` 会自动优先使用它。若暂不复制，功能仍可用，但回退到 `RenameHub.exe` 图标。
2. **经典注册**：在 NSIS/MSI/`renamehub-service.ps1` 的 HKLM 注册中：
   - 新增 `Software\Classes\Directory\Background\shell\RenameHub`；
   - 为 `*`、`Directory`、`Drive`、`Directory\Background` 四个 verb 增加 `MultiSelectModel=Player`；
   - 卸载时同步清理 `Directory\Background\shell\RenameHub`。
   新 `DllRegisterServer` 已对 HKCU 实现同样布局，可作对照。
3. **现代菜单（可选、默认建议随安装包提供但失败不阻塞）**：
   - 构建：在发布流水线用生产证书调用 `scripts/shell-modern-build.ps1 -CertPfx ... -Publisher ... -Version <VERSION>`，产物放入发布包（如 `resources\shell-modern\RenameHubContextMenu-<ver>-x64-sparse.msix`）。
   - 安装：在文件复制完成后调用 `scripts/shell-modern-register.ps1 -Action Install -Scope User -ExternalLocation "<安装目录>" -MsixPath "<msix>"`；失败时记录警告/日志，不使安装失败（经典菜单仍可用）。若安装器以管理员运行且需要所有用户可见，使用 `-Scope Machine`（**未实测**：`Add-AppxProvisionedPackage` 行为需在目标机验证）；至少应为当前安装用户注册（User scope 已验证）。
   - 卸载：先调用 `-Action Uninstall -ExternalLocation "<安装目录>"`（必要时 `-RemoveCertOnUninstall`），再删除文件；若生产证书由受信任 CA 签发，无需信任步骤，勿在正式版本中使用自签名测试证书。
   - 版本：MSIX `Version` 必须为 4 段且与 `VERSION` 对齐；包内容变化后提升版本（或先卸载旧包）。
   - Explorer 刷新：安装后提示用户新开窗口/重启 Explorer；安装器可选择 `-RestartExplorer`（会关闭用户 Explorer 窗口，需谨慎/交互确认）。
4. **回滚**：现代菜单独立于经典菜单；卸载 MSIX 包即回滚，不影响经典菜单。经典注册改动随安装包卸载清理。
5. **不修改**：`installer.nsi`、`renamehub.wxs`、`renamehub-service.ps1`、`README.md` 未由本任务改动，留给 lead 集成。

## 7. Windows 10 差异

- Windows 10（22H2）**不支持** `windows.fileExplorerContextMenus` 现代菜单；`AppxManifest.xml` 要求 22621+，`shell-modern-register.ps1 -Action Install` 在 build < 22621 时以退出码 5 拒绝并提示“经典菜单仍可用”。
- Windows 10 继续使用经典注册表菜单：`*`、`Directory`、`Drive`、`Directory\Background`、`MultiSelectModel=Player` 均由经典注册提供；`Directory\Background` 的 `IObjectWithSite` 回退在 Win10 经典菜单上尤其重要（部分情况下 `IShellItemArray` 为空）。
- 本次无 Windows 10 22H2 测试机，**Win10 未实测**；`scripts/shell-modern-verify.ps1 -Mode Classic` 设计为在 Win10 上可用（Shift+右键或直接右键），`-Mode Modern` 会自动 SKIP。
- 说明：`desktop10:ItemType Type="Drive"` 需要 22621；若未来需支持 Win11 21H2（22000），需拆分清单去掉 `desktop10` 条目并单独验证，当前不承诺。

## 8. 限制、风险与未测项

1. **现代菜单首次激活慢**（7–15 s，后续 2–7 s）：Explorer 启动 `dllhost.exe`/AppX 激活开销；处理器自身约 15 ms。其他第三方包命令也出现“正在加载…”。对用户体验有影响；V1.1 可选功能可接受，但需在发布说明中注明，并建议在安装后引导用户首次使用/重启 Explorer 预热。
2. **自签名证书信任**：`LocalMachine\TrustedPeople` 必需（管理员）；仅 `CurrentUser\TrustedPeople` 实测失败。生产必须使用受信任 CA 代码签名证书。
3. **ACL**：外部目录/DLL/ico/exe 需 `ALL APPLICATION PACKAGES:(RX)`；未授权时 `dllhost` 可能 `0x80070005`。安装脚本已授权，卸载回滚。
4. **经典 tweak 干扰**：若用户启用“恢复经典右键菜单”，现代菜单不显示；包命令会出现在经典菜单，可能与经典 verb 形成两个同名条目（两者都调用同一 DLL 时行为一致）。验证/使用现代菜单前需关闭该 tweak。
5. **未测项**：
   - Windows 10 22H2 实机（无环境）；
   - Win11 21H2（22000）——不在支持范围；
   - `-Scope Machine` / `Add-AppxProvisionedPackage` 多用户预置；
   - 通过现代菜单实际启动 `RenameHub.exe`（验证用 dump 模式避免启动当前安装的 0.1.0 应用；启动交接由 `--suite` 子进程哨兵与 `--launch-fail` 覆盖）；
   - 默认浏览器回退实际打开（为避免打开浏览器，测试用 `RENAMEHUB_SHELL_NO_BROWSER=1` 覆盖失败分支）；
   - 真实 Explorer 中经典菜单的 15 项多选与背景点击使用了临时 HKCU verb + 标题覆盖；由于临时 HKCU CLSID 覆盖会让 HKLM 旧 verb 也解析到新 DLL，菜单中会出现两个同名测试条目（点击任一条目都调用同一处理器）；临时 verb 的 `MultiSelectModel=Player` 已由 `shell-modern-classic-register.ps1 -Action Status`、`DllRegisterServer` 注册值与 `--suite` 验证。机器安装（HKLM）的 0.1.0 当前仍缺 `Directory\Background` 与 `MultiSelectModel`，需 lead 集成后复验；
   - OCR 对中文标题存在误识别，证据以截图 + dump JSON 为准；`ShellTitleOverride` 仅测试使用。
6. **共享环境干扰**：并行 agent 的 Hub 网络测试触发 Windows 防火墙提示、其他 agent 修改经典 tweak，可能造成 UI 自动化偶发失败；脚本加入重试/清理逻辑，最终通过结果见 §5。
7. **测试证书/私钥**：仅测试用途；已从证书存储移除并删除 PFX；`build\shell-modern\package` 中的 MSIX 为测试签名，不可作为正式发布物。
8. **代码签名**：正式发布仍需对 `RenameHubShellExt.dll`、`RenameHub.exe`、MSIX 与安装包统一签名；本任务未做正式签名。

## 9. 相关文件清单

- `engine/shell/RenameHubShellExt.cpp`：处理器（现代/经典共用；背景回退、多选、图标、诊断）
- `engine/shell/RenameHubShellExt.ico`：右键菜单小图标（来自 `apps/desktop/assets/icon.ico`）
- `engine/tests/shell_ext_test.cpp`：`--suite`/`--lifecycle`/`--dump`/`--background`/`--no-site`/`--launch-fail` 等
- `packaging/windows/msix/AppxManifest.xml`、`packaging/windows/msix/Assets/*.png`、`packaging/windows/msix/README.md`
- `scripts/shell-modern-build.ps1`：构建/签名稀疏 MSIX（测试证书或 PFX）
- `scripts/shell-modern-register.ps1`：Install/Uninstall/Status（证书信任、ACL、包注册、回滚）
- `scripts/shell-modern-classic-register.ps1`：经典 verb 注册/反注册/状态（HKCU/HKLM；测试/参考）
- `scripts/shell-modern-verify.ps1`：Modern/Classic/All 真实 Explorer + OCR 端到端验证
- `packaging/windows/MODERN-MENU.md`：本文件
