# RenameHub Windows 11 现代右键菜单稀疏包（MSIX）

本目录是 UI-005（Windows 11 一级/现代右键菜单）的包清单与资源。它只提供**包标识（package identity）**、COM 服务器声明和 `windows.fileExplorerContextMenus` 扩展声明，不携带应用二进制；`RenameHubShellExt.dll`、`RenameHubShellExt.ico`、`RenameHub.exe` 仍位于正常安装目录，注册时通过 `Add-AppxPackage -ExternalLocation <安装目录>` 关联。

## 文件

| 文件 | 说明 |
|---|---|
| `AppxManifest.xml` | 稀疏包清单：`com:SurrogateServer` + `desktop4:FileExplorerContextMenus`（文件 `*`、文件夹 `Directory`、文件夹背景 `Directory\Background`、驱动器 `Drive`） |
| `Assets/Square44x44Logo.png`、`Square150x150Logo.png`、`StoreLogo.png`、`Wide310x150Logo.png` | 包清单要求的图标资源，由 `apps/desktop/assets/icon.png` 生成 |
| `../MODERN-MENU.md` | 方案、安装/卸载、验证结果、Win10 差异、限制与 installer 集成建议 |

## 清单要点

- `Identity Name="RenameHubContextMenu"`、`Publisher="CN=RenameHub"`、`Version="0.1.0.0"`、`ProcessorArchitecture="x64"`。
  `Publisher` 必须与签名证书 Subject 一致；`shell-modern-build.ps1` 会在暂存副本中按参数重写 `Name`/`Publisher`/`Version`。
- `uap10:AllowExternalContent=true`：允许应用文件留在外部安装目录。
- `desktop4:Extension Category="windows.fileExplorerContextMenus"`：
  - `desktop5:ItemType Type="*"`（文件）、`Directory`（文件夹）、`Directory\Background`（文件夹背景）；
  - `desktop10:ItemType Type="Drive"`（驱动器，要求 Windows 11 22H2 / build 22621+）。
  - 所有条目复用同一个 CLSID `{6F1D2A3B-4C5E-4A7B-9D8C-1E2F3A4B5C6D}`，与 `engine/shell/RenameHubShellExt.cpp` 中的 `kShellExtClsid` 一致。
- `com:Extension Category="windows.comServer"`：`com:SurrogateServer` → `com:Class Id=... Path="RenameHubShellExt.dll" ThreadingModel="STA"`。Explorer 通过 `dllhost.exe` 以包身份加载该 DLL。
- `TargetDeviceFamily MinVersion="10.0.22621.0"`：现代菜单仅在 Windows 11 22H2+ 注册；Windows 10 不适用，继续使用经典注册表菜单。
- `Capabilities`：`runFullTrust`、`unvirtualizedResources`。
- 包内不包含 `RenameHubShellExt.dll`、`RenameHubShellExt.ico`、`RenameHub.exe`；它们位于外部安装目录。

## 外部安装目录要求

`Add-AppxPackage -ExternalLocation <dir>` 的 `<dir>` 至少包含：

- `RenameHubShellExt.dll`（与包清单 CLSID 匹配的 x64 构建）
- `RenameHubShellExt.ico`（可选但推荐；`GetIcon` 优先返回它，缺失时回退到 `RenameHub.exe` 图标。建议由 installer 从 `engine/shell/RenameHubShellExt.ico` 复制到安装目录）
- `RenameHub.exe`（清单 `Application/@Executable`；用于图标回退/启动）

`scripts/shell-modern-register.ps1 -Action Install` 会：

1. 校验 `RenameHubShellExt.dll` 与 `RenameHub.exe`（`-AllowMissingApp` 仅用于隔离测试）；
2. 在签名未受信任时，把签名证书公钥加入 `LocalMachine\TrustedPeople`（需要管理员）；
3. 为外部目录、DLL、ico、exe 授予 `ALL APPLICATION PACKAGES:(RX)`，供打包的 COM 代理进程读取；
4. 移除旧版本包并执行 `Add-AppxPackage -Path <msix> -ExternalLocation <dir>`；
5. 可选 `-RestartExplorer` 重启 Explorer（默认不重启；新开的 Explorer 窗口通常即可看到命令，若缺失请重启 Explorer 或注销重登）。

卸载时 `-Action Uninstall -ExternalLocation <dir>` 会移除当前用户包、回滚 ACL；`-RemoveCertOnUninstall` 会尽力删除测试证书信任；`-Scope Machine` 额外尝试 `Add-AppxProvisionedPackage`（未实测，见 MODERN-MENU.md）。

## 构建与签名

```powershell
# 测试证书（自签名；输出 build\shell-modern\package\*.msix 与 build-info.json）
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\shell-modern-build.ps1

# 生产证书（正式发布必须使用受信任的代码签名证书；可选时间戳）
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\shell-modern-build.ps1 `
  -CertPfx .\release.pfx -CertPassword '<password>' -TimestampUrl http://timestamp.digicert.com `
  -Publisher 'CN=<证书 Subject>'
```

构建脚本：

- 用 `MakeAppx.exe pack /o /d <stage> /nv /p <msix>` 打包（`/nv` 跳过外部文件存在性校验，稀疏包必需）；
- 测试证书由 `New-SelfSignedCertificate` 创建（`Cert:\CurrentUser\My`，Subject=`-Publisher`，FriendlyName 含 `TEST ONLY - NOT FOR RELEASE`），导出 `.pfx/.cer` 到 `build\shell-modern\package\signing\` 并用 `SignTool.exe` 签名；
- **测试证书仅用于开发验证，不得随正式版本发布**；验证结束后应删除 `build\shell-modern\package\signing\` 并移除证书信任。

## 已知限制（详见 MODERN-MENU.md）

- 首次打开现代菜单时，Explorer 启动打包 COM 代理（`dllhost.exe`）可能耗时数秒（本机实测 7–15 s；后续约 2–7 s），期间菜单显示“正在加载…”占位；处理器本身响应约 15 ms（调试日志实测）。这是 Explorer/AppX 激活开销，不是 `IExplorerCommand` 方法耗时。
- 自签名测试证书必须被 `LocalMachine\TrustedPeople` 信任；仅 `CurrentUser\TrustedPeople` 在本机实测仍报 `0x800B0109`（CERT_E_UNTRUSTEDROOT）。
- 若外部目录未授予 `ALL APPLICATION PACKAGES` 读取权限，`dllhost.exe` 加载 DLL 可能失败（`0x80070005`）。
- 现代菜单需要 Windows 11 22H2（22621+）；Windows 10 只支持经典菜单。
- 若启用了“恢复经典右键菜单”注册表项（`HKCU\Software\Classes\CLSID\{86ca1aa0-34aa-4e8b-a509-50c905bae2a2}`），Win11 会显示经典菜单；此时包命令仍会出现在经典菜单中（与经典注册表 verb 可能形成两个同名条目）。验证现代菜单前需移除该项。
- 卸载后已打开的 Explorer 窗口可能仍显示命令，关闭窗口或重启 Explorer 后消失。
