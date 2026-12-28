# Windows 打包（MSI / NSIS / 单文件便携 / ZIP 便携）

## 构建

前置：已运行 `Build All`（C++ Local Hub、前端、Electron 运行时均已就绪），本机有 NSIS 3.x 与 WiX 5。

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\build-windows-packages.ps1
```

产物在 `artifacts/win/`：

| 文件 | 形态 | 说明 |
|---|---|---|
| `RenameHub-<版本>-setup.exe` | NSIS 安装包 | 每用户安装到 `%LOCALAPPDATA%\Programs\RenameHub`，创建开始菜单/桌面快捷方式与卸载项 |
| `RenameHub-<版本>-portable.exe` | 单文件便携 | 首次运行解压到 `%LOCALAPPDATA%\RenameHub\Portable\<版本>-<构建>` 并启动；支持 `/EXTRACT` 仅解压 |
| `RenameHub-<版本>.msi` | MSI | WiX 5 构建，每用户安装；安装/卸载由 Windows Installer 管理 |
| `RenameHub-<版本>-win-x64-portable.zip` | ZIP 便携 | 解压后直接运行 `RenameHub.exe` |
| `SHA256SUMS.txt` | 校验和 | 四个产物的 SHA256 |

## 应用内容

- Electron 桌面壳（`RenameHub.exe`，已用 rcedit 写入图标与版本信息）
- `resources/app/`：桌面壳源码与图标
- `resources/hub/rh-hub.exe`：C++20 本机执行引擎
- `resources/hub/web/`：Vue 3 工作台静态资源
- `README.txt`：便携版使用说明

## MSI 说明

在本构建机上，Windows Installer 直接写入 `d3dcompiler_47.dll` 与 `vulkan-1.dll` 会返回错误 1310（系统拒绝写入），因此 MSI 包将这两个 Electron 运行时 DLL 放入 `optional-dlls/*.payload`，不放在根目录。实测 Electron 应用在缺少这两个 DLL 时仍可正常启动并完成全部功能；如某台机器需要它们，可将 `optional-dlls` 中的文件去掉 `.payload` 后缀后复制到安装根目录。

## 已完成的验证

- 打包应用（stage、NSIS 安装、MSI 安装、单文件便携解压、ZIP 解压）均通过 `apps/desktop/scripts/e2e-packaged.mjs`：`app.isPackaged=true`、预加载桥可用、内置 Hub 正常启动与退出、页面无报错。
- NSIS 安装/卸载、MSI 安装/卸载均验证了文件、快捷方式与卸载注册项的创建和清理。
- 单文件便携 `/EXTRACT` 解压与启动验证通过。

## 限制

- 安装包为每用户安装（`%LOCALAPPDATA%\Programs\RenameHub`），不写 `Program Files`，无需管理员权限。
- 尚未接入 Windows 服务、开机自启与资源管理器右键菜单；当前版本为 M0 预览。
- 未做代码签名；正式发布前需要签名证书与时间戳。
